#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>

#include "window-internal.h"
#include "drawing.h"
#include "events.h"
#include "main-dispatch.h"
#include "display.h"
#include "font.h"
#include "image.h"
#include "input.h"
#include "colors.h"
#include "replay-target.h"
#include "render-stats.h"
#include "selection.h"
#include "timeline.h"
#include "util.h"

Window SCREEN_WINDOW = None;

/* Optional GLX layer teardown hook. src/glx.c registers a callback here from a
 * constructor when GLX is built (GLX=0 compiles it out); the pointer stays NULL
 * and the call is skipped otherwise. A registered pointer is portable where a
 * weak reference to a possibly-absent symbol is not (Mach-O rejects it).
 */
void (*glxDrawableDestroyedHook)(Window drawable) = NULL;

static void ensureMappingListLock(void);

struct windowOpArgs {
    void (*fn)(Window);
    Window window;
};

static void windowOpOnMain(void *p)
{
    struct windowOpArgs *a = (struct windowOpArgs *) p;
    a->fn(a->window);
}

#ifdef __EMSCRIPTEN__
static Bool clampBorrowedOverlayToHost(Window window)
{
    WindowStruct *ws = GET_WINDOW_STRUCT(window);
    if (!ws || !ws->borrowedSdlWindow || !ws->overrideRedirect ||
        !ws->sdlWindow || SCREEN_WINDOW == None)
        return False;

    WindowStruct *screen = GET_WINDOW_STRUCT(SCREEN_WINDOW);
    Window *children = GET_CHILDREN(SCREEN_WINDOW);
    WindowStruct *host = NULL;
    for (size_t i = 0; i < screen->children.length; i++) {
        Window child = children[i];
        if (child == window || !IS_TYPE(child, WINDOW))
            continue;
        WindowStruct *candidate = GET_WINDOW_STRUCT(child);
        if (candidate && candidate->sdlWindow == ws->sdlWindow &&
            !candidate->borrowedSdlWindow) {
            host = candidate;
            break;
        }
    }
    if (!host)
        return False;

    int64_t minX = host->x;
    int64_t minY = host->y;
    int64_t maxX = (int64_t) host->x + host->w - ws->w;
    int64_t maxY = (int64_t) host->y + host->h - ws->h;
    if (maxX < minX)
        maxX = minX;
    if (maxY < minY)
        maxY = minY;

    int64_t clampedX = ws->x;
    if (clampedX < minX)
        clampedX = minX;
    else if (clampedX > maxX)
        clampedX = maxX;
    int64_t clampedY = ws->y;
    if (clampedY < minY)
        clampedY = minY;
    else if (clampedY > maxY)
        clampedY = maxY;
    int newX = clampToIntRange(clampedX);
    int newY = clampToIntRange(clampedY);
    if (newX == ws->x && newY == ws->y)
        return False;

    ws->x = newX;
    ws->y = newY;
    ws->needsPresent = True;
    invalidateWasmCanvasComposite();
    return True;
}
#endif

void runWindowOpOnMain(void (*fn)(Window), Window window)
{
    struct windowOpArgs a = {fn, window};
    runOnMainThread(windowOpOnMain, &a);
}

const WindowStruct *windowBackgroundSource(Window window, SDL_Point *tileOrigin)
{
    int64_t originX = 0, originY = 0;
    const WindowStruct *source = GET_WINDOW_STRUCT(window);
    while (source->background == (Pixmap) ParentRelative) {
        Window parent = GET_PARENT(window);
        if (parent == None || !IS_TYPE(parent, WINDOW))
            break;
        originX -= source->x;
        originY -= source->y;
        window = parent;
        source = GET_WINDOW_STRUCT(parent);
    }
    if (tileOrigin)
        *tileOrigin = (SDL_Point) {clampToInt(originX), clampToInt(originY)};
    return source;
}

void setWindowBackgroundPixmap(WindowStruct *windowStruct, Pixmap background)
{
    PixmapStruct *tile =
        background != None && background != (Pixmap) ParentRelative
            ? GET_PIXMAP_STRUCT(background)
            : NULL;
    retainPixmap(tile);
    releasePixmap(windowStruct->backgroundTile);
    windowStruct->background = background;
    windowStruct->backgroundTile = tile;
    windowStruct->hasBackgroundPixel = False;
}

void setWindowBackgroundPixel(WindowStruct *windowStruct, unsigned long pixel)
{
    /* The pixel replaces any background pixmap. */
    setWindowBackgroundPixmap(windowStruct, None);
    windowStruct->backgroundColor = pixel;
    windowStruct->hasBackgroundPixel = True;
}

/* For window surfaces, which have no alpha planes of their own. */
unsigned long resolvedWindowBackgroundColor(Window window)
{
    return colorWithOpaqueDefault(
        windowBackgroundSource(window, NULL)->backgroundColor);
}

void initWindowStruct(WindowStruct *windowStruct,
                      int x,
                      int y,
                      unsigned int width,
                      unsigned int height,
                      Visual *visual,
                      Colormap colormap,
                      Bool inputOnly,
                      unsigned long backgroundColor,
                      Pixmap backgroundPixmap)
{
    windowStruct->parent = None;
    initArray(&windowStruct->children, 0);
    windowStruct->x = x;
    windowStruct->y = y;
    windowStruct->w = width;
    windowStruct->h = height;
    windowStruct->hiDpiScaleX = 1.0;
    windowStruct->hiDpiScaleY = 1.0;
    windowStruct->hiDpiPromoted = False;
    windowStruct->hasResizeInc = False;
    windowStruct->widthInc = 0;
    windowStruct->heightInc = 0;
    windowStruct->baseWidth = 0;
    windowStruct->baseHeight = 0;
    windowStruct->minWidth = 0;
    windowStruct->minHeight = 0;
    windowStruct->liveResizeLastSeenW = 0;
    windowStruct->liveResizeLastSeenH = 0;
    windowStruct->liveResizeSettleTicks = 0;
    SDL_AtomicSet(&windowStruct->suppressSdlResizeEcho, 0);
    SDL_AtomicSet(&windowStruct->moveEchoValid, 0);
    windowStruct->moveEchoHostX = 0;
    windowStruct->moveEchoHostY = 0;
    SDL_AtomicSet(&windowStruct->suppressSdlShowMap, 0);
    windowStruct->snapEchoW = 0;
    windowStruct->snapEchoH = 0;
    windowStruct->inputOnly = inputOnly;
    windowStruct->colormap = colormap;
    windowStruct->visual = visual;
    windowStruct->sdlTexture = NULL;
    windowStruct->sdlTextureBytes = 0;
    windowStruct->sdlWindow = NULL;
    windowStruct->borrowedSdlWindow = False;
    windowStruct->glxMetalView = NULL;
    windowStruct->glxCompositeTexture = NULL;
    windowStruct->glxCompositeFlip = NULL;
    windowStruct->glxCompositeW = 0;
    windowStruct->glxCompositeH = 0;
    windowStruct->glxReadbackBuf = NULL;
    windowStruct->glxReadbackCap = 0;
    windowStruct->needsPresent = False;
    windowStruct->hasPresentRect = False;
    windowStruct->presentRect = (SDL_Rect) {0, 0, 0, 0};

    /* Region must be init'd before any union/clear; matches the
     * pixman_region32_init contract for visibleRegion above.
     */
    pixman_region32_init(&windowStruct->dirty);
    windowStruct->fullyDirty = False;
    windowStruct->hasPresented = False;
    windowStruct->contentsMergedToParent = False;
    windowStruct->sdlRenderer = NULL;
    windowStruct->presentRenderer = NULL;
    windowStruct->presentTexture = NULL;
    windowStruct->presentTexW = 0;
    windowStruct->presentTexH = 0;
    windowStruct->presentReadback = NULL;
    windowStruct->presentReadbackCap = 0;
    windowStruct->presentUsesSoftware = False;
    windowStruct->backgroundColor = backgroundColor;
    windowStruct->backgroundTile = NULL;
    setWindowBackgroundPixmap(windowStruct, backgroundPixmap);
    windowStruct->colormapWindowsCount = -1;
    windowStruct->colormapWindows = NULL;
    initArray(&windowStruct->properties, 0);
    windowStruct->windowName = NULL;
    windowStruct->icon = NULL;
    windowStruct->cursor = None;
    windowStruct->borderWidth = 0;
    windowStruct->borderPixel = 0;
    windowStruct->borderPixmap = None;
    windowStruct->depth = 0;
    windowStruct->bitGravity = ForgetGravity;
    windowStruct->winGravity = NorthWestGravity;
    windowStruct->mapState = UnMapped;
    windowStruct->eventMask = NoEventMask;
    windowStruct->creator = 0;
    windowStruct->selector = 0;
    windowStruct->doNotPropagateMask = NoEventMask;
    windowStruct->overrideRedirect = False;
    windowStruct->internal = False;
    shapeMaskInit(&windowStruct->shapeBounding);
    shapeMaskInit(&windowStruct->shapeClip);
    windowStruct->deferredTransientParent = None;
    windowStruct->deferredTransientApplied = False;
    windowStruct->popupParent = None;
    windowStruct->popupAnchorX = x;
    windowStruct->popupAnchorY = y;

    /* pixman_region32_init is the only safe zero state for a region; a
     * memset/bare zero would crash on the first fini. The valid flag stays
     * False so the next consumer recomputes from the real frame dimensions and
     * parent chain.
     */
    pixman_region32_init(&windowStruct->visibleRegion);
    windowStruct->visibleRegionValid = False;
    pixman_region32_init(&windowStruct->unobscuredRegion);
    windowStruct->unobscuredRegionValid = False;
#ifdef DEBUG_WINDOWS
    windowStruct->debugId = ((unsigned long) rand() << 16) | rand();
#endif /* DEBUG_WINDOWS */
}

/* Who else keeps textures on a window's renderer, and must let go of them
 * before it is destroyed. Only Xft asks so far; it lives in a library of its
 * own and cannot be named from here.
 */
enum { RENDERER_HOOK_SLOTS = 4 };
static void (*rendererHooks[RENDERER_HOOK_SLOTS])(SDL_Renderer *);
static pthread_mutex_t rendererHookLock = PTHREAD_MUTEX_INITIALIZER;

Bool registerRendererDestroyHook(void (*hook)(SDL_Renderer *))
{
    Bool added = False;
    pthread_mutex_lock(&rendererHookLock);
    for (int i = 0; i < RENDERER_HOOK_SLOTS && !added; i++) {
        if (rendererHooks[i] == hook) {
            added = True;
        } else if (!rendererHooks[i]) {
            rendererHooks[i] = hook;
            added = True;
        }
    }
    pthread_mutex_unlock(&rendererHookLock);
    return added;
}

void unregisterRendererDestroyHook(void (*hook)(SDL_Renderer *))
{
    pthread_mutex_lock(&rendererHookLock);
    for (int i = 0; i < RENDERER_HOOK_SLOTS; i++)
        if (rendererHooks[i] == hook)
            rendererHooks[i] = NULL;
    pthread_mutex_unlock(&rendererHookLock);
}

void destroyWindowRenderer(SDL_Renderer *renderer)
{
    if (!renderer)
        return;
    invalidatePutImageStagingTexture(renderer);
    invalidateTextCacheForRenderer(renderer);
    invalidateStippleStampsForRenderer(renderer);
    for (int i = 0; i < RENDERER_HOOK_SLOTS; i++) {
        pthread_mutex_lock(&rendererHookLock);
        void (*hook)(SDL_Renderer *) = rendererHooks[i];
        pthread_mutex_unlock(&rendererHookLock);
        if (hook)
            hook(renderer);
    }
    SDL_DestroyRenderer(renderer);
}

void releaseWindowPresentResources(WindowStruct *windowStruct)
{
#if defined(__APPLE__) && SDL_VERSION_ATLEAST(2, 0, 12)
    if (windowStruct->glxMetalView) {
        SDL_Metal_DestroyView(windowStruct->glxMetalView);
        windowStruct->glxMetalView = NULL;
    }
#endif

    /* The streaming texture belongs to presentRenderer, so it goes first.
     * presentRenderer is destroyed directly, not through destroyWindowRenderer:
     * the put-image, text, and stipple caches only ever build textures on the
     * window sdlRenderer or the SCREEN renderer, never on presentRenderer.
     */
    if (windowStruct->presentTexture) {
        SDL_DestroyTexture(windowStruct->presentTexture);
        windowStruct->presentTexture = NULL;
    }
    if (windowStruct->presentRenderer) {
        SDL_DestroyRenderer(windowStruct->presentRenderer);
        windowStruct->presentRenderer = NULL;
    }
    free(windowStruct->presentReadback);
    windowStruct->presentReadback = NULL;
    windowStruct->presentReadbackCap = 0;
    windowStruct->presentTexW = 0;
    windowStruct->presentTexH = 0;
    windowStruct->presentUsesSoftware = False;
}

/* Release the heap state a WindowStruct owns and the struct itself. SDL objects
 * bound to a renderer or window are the caller's to tear down first.
 */
static void freeWindowStructStorage(WindowStruct *windowStruct)
{
    freeArray(&windowStruct->children);
    for (size_t i = 0; i < windowStruct->properties.length; i++)
        freeWindowProperty(windowStruct->properties.array[i]);
    freeArray(&windowStruct->properties);
    free(windowStruct->windowName);
    if (windowStruct->icon)
        SDL_FreeSurface(windowStruct->icon);
    shapeMaskFree(&windowStruct->shapeBounding);
    shapeMaskFree(&windowStruct->shapeClip);
    free(windowStruct->colormapWindows);
    free(windowStruct->presentReadback);
    free(windowStruct->glxCompositeFlip);
    free(windowStruct->glxReadbackBuf);
    pixman_region32_fini(&windowStruct->visibleRegion);
    pixman_region32_fini(&windowStruct->unobscuredRegion);
    pixman_region32_fini(&windowStruct->dirty);
    releasePixmap(windowStruct->backgroundTile);
    free(windowStruct);
}

/* The CPU surface behind the root's software renderer. SDL does not hand it to
 * the renderer, so the root keeps it and frees it after the renderer.
 */
static SDL_Surface *screenSurface = NULL;

/* Screen window handles */

Bool initScreenWindow(Display *display)
{
    ensureMappingListLock();
    if (SCREEN_WINDOW == None) {
        SCREEN_WINDOW = ALLOC_XID();
        if (SCREEN_WINDOW == None) {
            LOG("Out of memory: Failed to allocate SCREEN_WINDOW in "
                "initScreenWindow!\n");
            return False;
        }
        SET_XID_TYPE(SCREEN_WINDOW, WINDOW);
        WindowStruct *window = malloc(sizeof(WindowStruct));
        if (!window) {
            FREE_XID(SCREEN_WINDOW);
            SCREEN_WINDOW = None;
            LOG("Out of memory: Failed to allocate SCREEN_WINDOW in "
                "initScreenWindow!\n");
            return False;
        }
        const Screen *screen = &GET_DISPLAY(display)->screens[0];
        initWindowStruct(window, 0, 0, screen->width, screen->height, NULL,
                         screen->cmap, False, 0, None);
        window->depth = screen->root_depth;
        setWindowBackgroundPixel(window, 0);
        SET_XID_VALUE(SCREEN_WINDOW, window);
        screenSurface = SDL_CreateRGBSurface(
            0, screen->width, screen->height, SDL_SURFACE_DEPTH,
            DEFAULT_RED_MASK, DEFAULT_GREEN_MASK, DEFAULT_BLUE_MASK,
            DEFAULT_ALPHA_MASK);
        window->sdlRenderer =
            screenSurface ? SDL_CreateSoftwareRenderer(screenSurface) : NULL;
        if (!window->sdlRenderer) {
            LOG("Creating the main renderer failed: %s\n", SDL_GetError());
            SDL_FreeSurface(screenSurface);
            screenSurface = NULL;
            freeWindowStructStorage(window);
            FREE_XID(SCREEN_WINDOW);
            SCREEN_WINDOW = None;
            return False;
        }
        window->mapState = Mapped;
    }
    return True;
}

static void destroyScreenWindowImpl(Display *display)
{
    requireMainEventThread("destroyScreenWindow");
    if (SCREEN_WINDOW != None) {
        size_t i;
        Window *children = GET_CHILDREN(SCREEN_WINDOW);
        WindowStruct *windowStruct = GET_WINDOW_STRUCT(SCREEN_WINDOW);
        for (i = 0; i < windowStruct->children.length; i++)
            destroyWindow(display, children[i], False);

        /* A grab taken directly on the root survives the child teardown above,
         * so drop it before SCREEN_WINDOW goes away to avoid stale grab state
         * across a display close/reopen.
         */
        releaseActiveGrabsForUnviewableWindow(display, SCREEN_WINDOW);
        destroyWindowRenderer(windowStruct->sdlRenderer);
        windowStruct->sdlRenderer = NULL;
        renderStatsTextureLevelReset();
        SDL_FreeSurface(screenSurface);
        screenSurface = NULL;

        /* The root carries real heap state: properties (the HiDPI scale, the
         * EWMH _NET_SUPPORTED / _NET_SUPPORTING_WM_CHECK advertisement), a name
         * if a client ever called XStoreName on it, and a colormap-window list.
         * It shares the release with destroyWindow so none of it leaks once per
         * display cycle.
         */
        freeWindowStructStorage(windowStruct);
        FREE_XID(SCREEN_WINDOW);
        SCREEN_WINDOW = None;
    }
}

static void destroyScreenWindowOnMain(void *p)
{
    destroyScreenWindowImpl((Display *) p);
}

void destroyScreenWindow(Display *display)
{
    if (!libx11CompatOnMainEventThread()) {
        runOnMainThread(destroyScreenWindowOnMain, display);
        return;
    }
    destroyScreenWindowImpl(display);
}

static WindowSdlIdMapper *mappingListStart = NULL;

/* The mapping list is touched both by client threads (X{Create,Destroy}Window)
 * and by the SDL event-pump thread which translates SDL_WINDOW events back to X
 * Windows. Without a lock the linked list insert/unlink races, and a concurrent
 * malloc/free corrupts the chain.
 */
static SDL_mutex *mappingListLock = NULL;

/* initScreenWindow primes the mutex on the single-threaded XOpenDisplay path
 * before SDL_Window / event-pump threads can reach the register / lookup
 * helpers; subsequent callers are harmless no-ops. If SDL_CreateMutex fails the
 * lock stays NULL and the lock/unlock wrappers below skip the SDL call. That is
 * better than crashing on an unrecoverable allocator fail.
 */
static void ensureMappingListLock(void)
{
    if (!mappingListLock) {
        mappingListLock = SDL_CreateMutex();
        if (!mappingListLock)
            LOG("%s: SDL_CreateMutex failed; mapping list will run "
                "unsynchronized: %s\n",
                __func__, SDL_GetError());
    }
}

static void lockMappingList(void)
{
    if (mappingListLock)
        SDL_LockMutex(mappingListLock);
}

static void unlockMappingList(void)
{
    if (mappingListLock)
        SDL_UnlockMutex(mappingListLock);
}

static WindowSdlIdMapper *findMapperByIdLocked(Uint32 sdlWindowId)
{
    for (WindowSdlIdMapper *mapper = mappingListStart; mapper;
         mapper = mapper->next) {
        if (mapper->sdlWindowId == sdlWindowId)
            return mapper;
    }
    return NULL;
}

void deleteWindowMapping(Window window)
{
    ensureMappingListLock();
    lockMappingList();

    /* Indirect pointer walk: link points at the slot that references the
     * current node, so unlinking the head needs no special case.
     */
    WindowSdlIdMapper **link = &mappingListStart;
    while (*link) {
        if ((*link)->window == window) {
            WindowSdlIdMapper *victim = *link;
            *link = victim->next;
            free(victim);
            break;
        }
        link = &(*link)->next;
    }
    unlockMappingList();
}

void registerWindowMapping(Window window, Uint32 sdlWindowId)
{
    ensureMappingListLock();
    lockMappingList();
    WindowSdlIdMapper *mapper = findMapperByIdLocked(sdlWindowId);
    if (!mapper) {
        mapper = malloc(sizeof(WindowSdlIdMapper));
        if (!mapper) {
            unlockMappingList();
            LOG("Failed to allocate mapping object to map xWindow to SDL "
                "window ID!\n");
            return;
        }
        mapper->next = mappingListStart;
        mappingListStart = mapper;
        mapper->sdlWindowId = sdlWindowId;
    }
    mapper->window = window;
    unlockMappingList();
}

int clampToIntRange(int64_t v)
{
    if (v > INT_MAX)
        return INT_MAX;
    if (v < INT_MIN)
        return INT_MIN;
    return (int) v;
}

/* Accumulate in int64 so a deeply nested tree or a hostile window position
 * cannot wrap before the result is clamped, matching this file's overflow
 * discipline for hostile geometry (see rectDistanceSq).
 */
static void windowAbsoluteOrigin64(Window window,
                                   int64_t *xReturn,
                                   int64_t *yReturn)
{
    int64_t x = 0, y = 0;
    while (window != None && window != SCREEN_WINDOW) {
        int wx = 0, wy = 0;
        GET_WINDOW_POS(window, wx, wy);
        x += wx;
        y += wy;
        window = GET_PARENT(window);
    }
    *xReturn = x;
    *yReturn = y;
}

void windowAbsoluteOrigin(Window window, int *xReturn, int *yReturn)
{
    int64_t x = 0, y = 0;
    windowAbsoluteOrigin64(window, &x, &y);
    *xReturn = clampToIntRange(x);
    *yReturn = clampToIntRange(y);
}

void translateWindowPoint(Window sourceWindow,
                          Window destinationWindow,
                          int sourceX,
                          int sourceY,
                          int *destinationXReturn,
                          int *destinationYReturn)
{
    int64_t sourceAbsX = 0, sourceAbsY = 0;
    int64_t destAbsX = 0, destAbsY = 0;
    windowAbsoluteOrigin64(sourceWindow, &sourceAbsX, &sourceAbsY);
    windowAbsoluteOrigin64(destinationWindow, &destAbsX, &destAbsY);
    *destinationXReturn =
        clampToIntRange(sourceAbsX + (int64_t) sourceX - destAbsX);
    *destinationYReturn =
        clampToIntRange(sourceAbsY + (int64_t) sourceY - destAbsY);
}

/* Decoration offset of the decorated top-level whose logical rectangle contains
 * (logicalX, logicalY). Each native window is placed independently by the host
 * WM, so the gap between where X thinks a window sits and where the host drew
 * its content differs per window (a window near the top of the screen is pushed
 * down further than one lower down). A posted menu shell's logical origin is
 * its cascade button, which lies inside its owning window, so matching by
 * containment applies that specific window's offset, and the nearest window is
 * used for the rare menu whose origin lands just outside every rectangle.
 * Squared distance from a point to a rectangle, 0 when inside. int64 throughout
 * to match this file's overflow discipline for hostile geometry.
 */
static int64_t rectDistanceSq(int px, int py, int rx, int ry, int rw, int rh)
{
    int64_t right = (int64_t) rx + rw, bottom = (int64_t) ry + rh;
    int64_t dx =
        px < rx ? (int64_t) rx - px : (px > right ? (int64_t) px - right : 0);
    int64_t dy =
        py < ry ? (int64_t) ry - py : (py > bottom ? (int64_t) py - bottom : 0);
    return dx * dx + dy * dy;
}

/* The decorated top-level owning (logicalX, logicalY): the top-most one whose
 * rectangle contains the point, else the nearest. Walks top-down (children run
 * bottom-to-top) so an overlapping stack resolves to the top-most owner the
 * menu was posted from. NULL when no decorated top-level exists.
 */
static WindowStruct *decoratedWindowAt(int logicalX, int logicalY)
{
    if (SCREEN_WINDOW == None)
        return NULL;

    WindowStruct *screenStruct = GET_WINDOW_STRUCT(SCREEN_WINDOW);
    Window *children = GET_CHILDREN(SCREEN_WINDOW);
    WindowStruct *nearest = NULL;
    int64_t nearestDistSq = 0;
    for (size_t i = screenStruct->children.length; i-- > 0;) {
        if (!IS_TYPE(children[i], WINDOW))
            continue;
        WindowStruct *childStruct = GET_WINDOW_STRUCT(children[i]);
        if (!childStruct->sdlWindow || childStruct->overrideRedirect)
            continue;

        int rx = childStruct->x, ry = childStruct->y;
        int rw = (int) childStruct->w, rh = (int) childStruct->h;
        if ((int64_t) logicalX >= rx &&
            (int64_t) logicalX < (int64_t) rx + rw &&
            (int64_t) logicalY >= ry && (int64_t) logicalY < (int64_t) ry + rh)
            return childStruct;

        /* No rectangle contains the point when a menu drops below or beside its
         * owner. Track the nearest decorated window instead of falling back to
         * an arbitrary one, so a dropdown just past its owner still picks that
         * owner's offset.
         */
        int64_t distSq = rectDistanceSq(logicalX, logicalY, rx, ry, rw, rh);
        if (!nearest || distSq < nearestDistSq) {
            nearest = childStruct;
            nearestDistSq = distSq;
        }
    }
    return nearest;
}

static Bool decoratedWindowOffsetAt(int logicalX,
                                    int logicalY,
                                    int *offsetX,
                                    int *offsetY)
{
    *offsetX = 0;
    *offsetY = 0;
    WindowStruct *owner = decoratedWindowAt(logicalX, logicalY);
    if (!owner)
        return False;
    int hostX = 0, hostY = 0;
    SDL_GetWindowPosition(owner->sdlWindow, &hostX, &hostY);
    *offsetX = hostX - owner->x;
    *offsetY = hostY - owner->y;
    return True;
}

static Bool decoratedWindowHostAnchorAt(int logicalX,
                                        int logicalY,
                                        int *rootX,
                                        int *rootY,
                                        int *hostX,
                                        int *hostY)
{
    WindowStruct *owner = decoratedWindowAt(logicalX, logicalY);
    if (!owner)
        return False;
    *rootX = owner->x;
    *rootY = owner->y;
    SDL_GetWindowPosition(owner->sdlWindow, hostX, hostY);
    return True;
}

void topLevelWindowHostPosition(Window window,
                                int logicalX,
                                int logicalY,
                                int *hostX,
                                int *hostY)
{
    *hostX = logicalX;
    *hostY = logicalY;
    if (!IS_TOP_LEVEL(window) || !GET_WINDOW_STRUCT(window)->overrideRedirect)
        return;

    WindowStruct *ws = GET_WINDOW_STRUCT(window);

    /* Only promoted windows carry physical-pixel geometry; a self-scaling
     * toolkit records a >1 backing ratio but keeps X11 geometry logical, so
     * effectiveHiDpiScale collapses it to 1.0 and this transform is skipped.
     */
    double sx = effectiveHiDpiScaleX(ws);
    double sy = effectiveHiDpiScaleY(ws);
    if (sx > 1.0 || sy > 1.0) {
        int rootX = 0, rootY = 0, anchorHostX = 0, anchorHostY = 0;
        if (decoratedWindowHostAnchorAt(logicalX, logicalY, &rootX, &rootY,
                                        &anchorHostX, &anchorHostY)) {
            *hostX = clampToIntRange(
                (int64_t) anchorHostX +
                (int64_t) lround(((double) logicalX - rootX) / sx));
            *hostY = clampToIntRange(
                (int64_t) anchorHostY +
                (int64_t) lround(((double) logicalY - rootY) / sy));
            return;
        }
    }

    int offsetX = 0, offsetY = 0;
    if (decoratedWindowOffsetAt(logicalX, logicalY, &offsetX, &offsetY)) {
        *hostX += offsetX;
        *hostY += offsetY;
    }
}

void topLevelWindowLogicalPosition(Window window,
                                   int hostX,
                                   int hostY,
                                   int *logicalX,
                                   int *logicalY)
{
    *logicalX = hostX;
    *logicalY = hostY;
    if (!IS_TOP_LEVEL(window) || !GET_WINDOW_STRUCT(window)->overrideRedirect)
        return;

    /* Undo the same per-window offset the forward mapping applied. The
     * override- redirect window's stored logical origin identifies its owning
     * decorated window by containment, so the two directions stay consistent
     * even when several native windows sit at different host offsets.
     */
    int wx = 0, wy = 0;
    GET_WINDOW_POS(window, wx, wy);
    WindowStruct *ws = GET_WINDOW_STRUCT(window);
    double sx = effectiveHiDpiScaleX(ws);
    double sy = effectiveHiDpiScaleY(ws);
    if (sx > 1.0 || sy > 1.0) {
        int rootX = 0, rootY = 0, anchorHostX = 0, anchorHostY = 0;
        if (decoratedWindowHostAnchorAt(wx, wy, &rootX, &rootY, &anchorHostX,
                                        &anchorHostY)) {
            *logicalX = clampToIntRange(
                (int64_t) rootX +
                (int64_t) lround(((double) hostX - anchorHostX) * sx));
            *logicalY = clampToIntRange(
                (int64_t) rootY +
                (int64_t) lround(((double) hostY - anchorHostY) * sy));
            return;
        }
    }
    int offsetX = 0, offsetY = 0;
    if (decoratedWindowOffsetAt(wx, wy, &offsetX, &offsetY)) {
        *logicalX -= offsetX;
        *logicalY -= offsetY;
    }
}

/* Collect mapped override-redirect top-levels that own an SDL window. The
 * snapshot compositor uses this to fold popup menus and dialog shells into an
 * in-process capture. Sourcing from the realized-window mapping list rather
 * than SCREEN_WINDOW's children array is deliberate: a freshly posted Motif
 * menu shell is realized and mapped here (with a valid SDL window) before it
 * appears in the root's children array, so a children-only scan misses exactly
 * the popup a snapshot is trying to capture. Fills out[0..max) and returns the
 * count written; entries are in most-recently-realized-first order.
 */
size_t collectMappedOverrideRedirectWindows(Window *out, size_t max)
{
    size_t written = 0;
    ensureMappingListLock();
    lockMappingList();
    for (WindowSdlIdMapper *m = mappingListStart; m && written < max;
         m = m->next) {
        if (!IS_TYPE(m->window, WINDOW))
            continue;

        WindowStruct *ws = GET_WINDOW_STRUCT(m->window);
        if (ws && ws->overrideRedirect && ws->mapState == Mapped &&
            ws->sdlWindow)
            out[written++] = m->window;
    }
    unlockMappingList();
    return written;
}

/* Find the parent surface to anchor an override-redirect popup to, for the SDL3
 * xdg_popup path. A Wayland client cannot self-position a top-level, so a menu
 * must be born as a popup positioned relative to an already-mapped parent. Pick
 * the innermost mapped realized window whose rectangle contains the popup's
 * top-left anchor: for a menu dropping off a menu bar that is the application
 * shell, and for a cascade submenu it is the parent menu popup, a smaller rect
 * that also contains the anchor, so smallest-area-wins yields the correct
 * grab-chain parent.
 *
 * Returns None when nothing contains the anchor, in which case the caller keeps
 * the absolute-position top-level path. The offset is computed in the same X11
 * logical coordinates both windows were positioned in, so their difference
 * recovers exactly the offset the toolkit intended regardless of where the host
 * actually placed the parent. Stacking position of a window among the root's
 * children, higher meaning closer to the top; -1 when it is not a direct root
 * child. Root children run bottom-to-top, so the index is the stacking rank
 * directly.
 */
static ptrdiff_t rootStackIndex(Window window)
{
    if (SCREEN_WINDOW == None)
        return -1;
    WindowStruct *screenStruct = GET_WINDOW_STRUCT(SCREEN_WINDOW);
    if (!screenStruct)
        return -1;
    Window *children = GET_CHILDREN(SCREEN_WINDOW);
    for (size_t i = 0; i < screenStruct->children.length; i++)
        if (children[i] == window)
            return (ptrdiff_t) i;
    return -1;
}

Window findPopupParentToplevel(Window popup, int *offsetX, int *offsetY)
{
    WindowStruct *pop = GET_WINDOW_STRUCT(popup);
    if (!pop)
        return None;
    long long anchorX = pop->x;
    long long anchorY = pop->y;
    Window best = None;
    long long bestArea = 0;
    ptrdiff_t bestStack = -1;
    ensureMappingListLock();
    lockMappingList();
    for (WindowSdlIdMapper *m = mappingListStart; m; m = m->next) {
        if (m->window == popup || !IS_TYPE(m->window, WINDOW))
            continue;
        WindowStruct *ws = GET_WINDOW_STRUCT(m->window);
        if (!ws || !ws->sdlWindow || ws->borrowedSdlWindow ||
            ws->mapState != Mapped)
            continue;

        /* w/h may be HiDPI-promoted to physical pixels while x/y and the popup
         * anchor stay in logical points, so normalize the extent back to
         * logical before the test. effectiveHiDpiScale is 1.0 for self-scaling
         * toolkits such as Motif, leaving this a no-op there. All math is
         * widened to 64 bits so the extent and area cannot overflow. Adjacent
         * cascade/menu-bar popups commonly anchor exactly on the right or
         * bottom edge, so accept those edges as containing the anchor for
         * parent selection.
         */
        long long left = popupAnchorOriginX(ws);
        long long top = popupAnchorOriginY(ws);
        long long extentW =
            (long long) ((double) ws->w / effectiveHiDpiScaleX(ws) + 0.5);
        long long extentH =
            (long long) ((double) ws->h / effectiveHiDpiScaleY(ws) + 0.5);
        long long right = left + extentW;
        long long bottom = top + extentH;
        if (anchorX < left || anchorY < top || anchorX > right ||
            anchorY > bottom)
            continue;

        /* Skip a degenerate zero-area parent: a mapped window transiently sized
         * to zero in a dimension (Motif does this mid-setup) would otherwise
         * win as the "smallest" containing rect and misanchor the popup onto an
         * invisible artifact.
         */
        if (extentW <= 0 || extentH <= 0)
            continue;

        /* Clamp each extent to int range before multiplying so a hostile
         * dimension cannot overflow the signed area (INT_MAX squared stays
         * below LLONG_MAX), matching this file's overflow discipline. Real
         * windows sit far below the cap, so selection ordering is unchanged.
         */
        if (extentW > INT_MAX)
            extentW = INT_MAX;
        if (extentH > INT_MAX)
            extentH = INT_MAX;
        long long area = extentW * extentH;

        /* Smallest containing rect wins (the menu shell over the app shell, the
         * parent popup over its toplevel). On an exact area tie between two
         * overlapping toplevels, prefer the one higher in the root stacking:
         * that is the window whose menu bar was just activated and raised, so
         * the popup anchors to it instead of jumping to an equal-sized sibling
         * behind it.
         */
        if (best == None || area < bestArea) {
            best = m->window;
            bestArea = area;
            bestStack = rootStackIndex(m->window);
        } else if (area == bestArea) {
            ptrdiff_t stack = rootStackIndex(m->window);
            if (stack > bestStack) {
                best = m->window;
                bestStack = stack;
            }
        }
    }
    if (best != None) {
        WindowStruct *pws = GET_WINDOW_STRUCT(best);

        /* Same parent origin the containment test above and
         * repositionAnchoredPopup use, so the create-time offset cannot drift
         * from the later reposition. Clamp to int range like the rest of this
         * file's geometry math so a hostile anchor cannot wrap the offset.
         */
        if (offsetX)
            *offsetX = clampToIntRange(anchorX - popupAnchorOriginX(pws));
        if (offsetY)
            *offsetY = clampToIntRange(anchorY - popupAnchorOriginY(pws));
    }
    unlockMappingList();
    return best;
}

/* Collect realized override-redirect popups anchored to parent, so the caller
 * can tear them down before it destroys parent's SDL window. On SDL3
 * SDL_DestroyWindow recursively destroys owned popup children, which would
 * leave their WindowStruct pointing at a freed SDL_Window; unrealizing them
 * first through our own path frees their present resources and clears
 * sdlWindow. Fills out[0..max) and returns the count written.
 */
size_t collectPopupChildren(Window parent, Window *out, size_t max)
{
    size_t written = 0;
    ensureMappingListLock();
    lockMappingList();
    for (WindowSdlIdMapper *m = mappingListStart; m && written < max;
         m = m->next) {
        if (!IS_TYPE(m->window, WINDOW))
            continue;
        WindowStruct *ws = GET_WINDOW_STRUCT(m->window);
        if (ws && ws->popupParent == parent && ws->sdlWindow)
            out[written++] = m->window;
    }
    unlockMappingList();
    return written;
}

Window getWindowFromId(Uint32 sdlWindowId)
{
    /* Read the Window value while holding the lock; returning the node pointer
     * would expose a use-after-free window if another thread unlinked and freed
     * the node between unlock and dereference.
     */
    ensureMappingListLock();
    lockMappingList();
    WindowSdlIdMapper *mapper = findMapperByIdLocked(sdlWindowId);
    Window result = mapper ? mapper->window : None;
    unlockMappingList();
    LOG("Got window %lu for id %u\n", result, sdlWindowId);
    return result;
}

static void applyChildResizeGravity(Window child,
                                    int oldParentWidth,
                                    int oldParentHeight,
                                    int newParentWidth,
                                    int newParentHeight,
                                    int *dx,
                                    int *dy)
{
    WindowStruct *childStruct = GET_WINDOW_STRUCT(child);
    int widthDelta = newParentWidth - oldParentWidth;
    int heightDelta = newParentHeight - oldParentHeight;
    *dx = 0;
    *dy = 0;

    switch (childStruct->winGravity) {
    case NorthGravity:
    case CenterGravity:
    case SouthGravity:
        *dx = widthDelta / 2;
        break;
    case NorthEastGravity:
    case EastGravity:
    case SouthEastGravity:
        *dx = widthDelta;
        break;
    default:
        break;
    }

    switch (childStruct->winGravity) {
    case WestGravity:
    case CenterGravity:
    case EastGravity:
        *dy = heightDelta / 2;
        break;
    case SouthWestGravity:
    case SouthGravity:
    case SouthEastGravity:
        *dy = heightDelta;
        break;
    default:
        break;
    }

    childStruct->x += *dx;
    childStruct->y += *dy;
}

/* When a parent is resized, children are repositioned according to their
 * win_gravity. The X protocol reports these implicit moves with GravityNotify
 * only: the child's geometry relative to its parent changed, but it was not
 * reconfigured, so no ConfigureNotify is generated. Descendants deeper than the
 * moved child keep their parent-relative geometry and receive nothing. Contents
 * move with the window, so no Expose is owed here either; callers that wiped
 * the subtree first are responsible for re-exposing it.
 *
 * UnmapGravity children (win_gravity value 0) are unmapped on parent resize;
 * unmapWindowInternal drives the normal UnmapNotify (from_configure=True) and
 * parent-exposure flow without bumping the request counter, and the client is
 * expected to remap.
 */
void postResizeConfigureForMappedChildren(Display *display,
                                          Window window,
                                          int oldWidth,
                                          int oldHeight,
                                          int newWidth,
                                          int newHeight)
{
    WindowStruct *windowStruct = GET_WINDOW_STRUCT(window);
    Window *children = GET_CHILDREN(window);
    for (size_t i = 0; i < windowStruct->children.length; i++) {
        Window child = children[i];
        WindowStruct *childStruct = GET_WINDOW_STRUCT(child);
        if (childStruct->mapState != Mapped)
            continue;

        if (childStruct->winGravity == UnmapGravity) {
            unmapWindowInternal(display, child, True);
            continue;
        }

        int dx = 0, dy = 0;
        applyChildResizeGravity(child, oldWidth, oldHeight, newWidth, newHeight,
                                &dx, &dy);
        if (dx == 0 && dy == 0)
            continue;

        postEvent(display, child, GravityNotify);
    }
    /* The children moved after the resize invalidated the clip regions. */
    invalidateVisibleRegionForTopLevel(window);
}

Window getContainingWindow(Window window, int x, int y)
{
    WindowStruct *windowStruct = (window != None && IS_TYPE(window, WINDOW))
                                     ? GET_WINDOW_STRUCT(window)
                                     : NULL;
    if (!windowPointInsideBoundingShape(windowStruct, x, y))
        return None;

    Window child = getDirectChildContainingPoint(window, x, y);
    if (child != None) {
        int childX = 0, childY = 0;
        GET_WINDOW_POS(child, childX, childY);
        return getContainingWindow(child, x - childX, y - childY);
    }
    return window;
}

Bool windowPointInsideBoundingShape(WindowStruct *windowStruct, int x, int y)
{
    if (!windowStruct || !windowStruct->shapeBounding.mask)
        return True;

    return shapeSurfaceContains(windowStruct->shapeBounding.mask,
                                windowStruct->shapeBounding.offsetX,
                                windowStruct->shapeBounding.offsetY, x, y);
}

Window getDirectChildContainingPoint(Window window, int x, int y)
{
    if (window == None || !IS_TYPE(window, WINDOW))
        return None;

    Window *children = GET_CHILDREN(window);
    for (size_t i = GET_WINDOW_STRUCT(window)->children.length; i > 0; i--) {
        Window child = children[i - 1];
        if (!isWindowEffectivelyViewable(child))
            continue;
        WindowStruct *childStruct = GET_WINDOW_STRUCT(child);

        /* Library plumbing is invisible to the tree walk, so it must be
         * invisible to the pointer as well. The internal preedit window sits
         * mapped over the client's caret while composing; letting it win the
         * hit test would hand the client crossing events and a subwindow XID
         * for a window XQueryTree denies exists, and steal the pointer from the
         * widget underneath. Every pointer descent funnels through here.
         */
        if (childStruct->internal)
            continue;

        int childX = 0, childY = 0;
        int childW = 0, childH = 0;
        GET_WINDOW_POS(child, childX, childY);
        GET_WINDOW_DIMS(child, childW, childH);
        if (x >= childX && x < childX + childW && y >= childY &&
            y < childY + childH &&
            windowPointInsideBoundingShape(childStruct, x - childX,
                                           y - childY)) {
            return child;
        }
    }
    return None;
}

void removeChildFromParent(Window child)
{
    if (child == SCREEN_WINDOW)
        return;

    Window parent = GET_PARENT(child);
    if (parent != None) {
        /* Tear-down may have already invalidated this top-level subtree via the
         * map-state change; calling again is a cheap no-op walk but keeps the
         * contract that any sibling-list edit leaves cached visible regions
         * stale.
         */
        invalidateVisibleRegionForTopLevel(child);
        ssize_t childIndex =
            findInArray(&GET_WINDOW_STRUCT(parent)->children, (void *) child);
        if (childIndex != -1) {
            removeArray(&GET_WINDOW_STRUCT(parent)->children,
                        (size_t) childIndex, True);
        }
    }
}

/* X releases an active pointer or keyboard grab when its grab window becomes
 * unviewable. Mirror that on unmap and destroy: a Motif menu grabs the pointer
 * on its override-redirect shell, and when the shell is unmapped on selection
 * the grab must drop, or every later pointer event routes to the now-invisible
 * shell and the application appears frozen. The grab window is unviewable when
 * the window losing viewability is the grab window itself or one of its
 * ancestors.
 */
void releaseActiveGrabsForUnviewableWindow(Display *display, Window window)
{
    Window pointerGrabWindow = getGrabbedPointerWindow();
    if (pointerGrabWindow != None &&
        (pointerGrabWindow == window || isParent(window, pointerGrabWindow)))
        XUngrabPointer(display, CurrentTime);
    Window keyboardGrabWindow = getGrabbedKeyboardWindow();
    if (keyboardGrabWindow != None &&
        (keyboardGrabWindow == window || isParent(window, keyboardGrabWindow)))
        XUngrabKeyboard(display, CurrentTime);
}

#ifdef __EMSCRIPTEN__
static void restoreMappedCanvasAfterDestroy(Window destroyed)
{
    if (SCREEN_WINDOW == None)
        return;

    WindowStruct *screen = GET_WINDOW_STRUCT(SCREEN_WINDOW);
    Window *children = GET_CHILDREN(SCREEN_WINDOW);
    WindowStruct *best = NULL;
    uint64_t bestArea = 0;
    for (size_t i = 0; i < screen->children.length; i++) {
        Window sibling = children[i];
        if (sibling == destroyed || !IS_TYPE(sibling, WINDOW))
            continue;
        WindowStruct *ws = GET_WINDOW_STRUCT(sibling);
        if (!ws || !ws->sdlWindow || ws->borrowedSdlWindow ||
            ws->mapState != Mapped)
            continue;
        uint64_t area = (uint64_t) ws->w * (uint64_t) ws->h;
        if (area > bestArea) {
            best = ws;
            bestArea = area;
        }
    }
    if (best)
        SDL_SetWindowSize(best->sdlWindow, clampToIntRange((int64_t) best->w),
                          clampToIntRange((int64_t) best->h));
}
#endif

void destroyWindow(Display *display, Window window, Bool freeParentData)
{
    /* Tears down the SDL window/renderer (SDL_DestroyWindow /
     * SDL_DestroyRenderer via unrealizeTopLevelWindow), main-thread-only on
     * macOS. Reached only via the routed XDestroyWindow/XDestroySubwindows
     * entry points and internal main-thread teardown/recursion, so assert the
     * invariant at the SDL source.
     */
    requireMainEventThread("destroyWindow");
    flushTextStampsForWindow(window);
    selectionOwnerDestroyed(display, window);

    /* Drain pre-cascade stale events for this window FIRST, before any
     * recursion. A focused descendant whose revert lands on this window would
     * otherwise queue FocusIn(window) during the recursion, and a naive discard
     * at the end of this function would erase it. The order is: drain own stale
     * events -> recurse (children's reverts may queue events for this window,
     * all survive) -> own revert -> teardown -> DestroyNotify.
     */
    timelineTapDestroy(window);
    discardQueuedEventsForWindow(display, window);

    size_t i;
    WindowStruct *windowStruct = GET_WINDOW_STRUCT(window);
    Window *children = GET_CHILDREN(window);
    for (i = 0; i < windowStruct->children.length; i++)
        destroyWindow(display, children[i], False);

    /* Unmap any SDL3 xdg_popup anchored to this window before its SDL window is
     * destroyed below. An override-redirect popup is a sibling under the root,
     * not an X child, so the recursion above never reaches it; yet SDL owns it
     * as a popup child and SDL_DestroyWindow would free it here, leaving the
     * popup's WindowStruct with a dangling sdlWindow that later
     * configure/teardown paths would touch. Only a realized window can be a
     * popup parent, so the sdlWindow gate skips the mapping-list walk for the
     * unrealized child widgets that make up the bulk of a destroyed tree.
     */
    if (windowStruct->sdlWindow)
        drainAnchoredPopups(display, window);

    /* Auto-revert per Xlib spec; post-order recursion means each ancestor's
     * check sees the updated focus as the cascade unwinds.
     */
    revertKeyboardFocusForDestroyedWindow(display, window);

    /* Drop any passive button grabs on this window so a later XID reuse cannot
     * route events through a stale grab entry.
     */
    releaseButtonGrabsForWindow(window);

    /* A destroyed window is unviewable, so release any active pointer/keyboard
     * grab it held for the same reason XUnmapWindow does.
     */
    releaseActiveGrabsForUnviewableWindow(display, window);

    /* Clear cached pointer-target XIDs so a queued SDL motion event does not
     * drive postPointerCrossingEvents -> buildWindowPathToRoot into this
     * window's freed WindowStruct. ASan caught this on the test-xtest path
     * where XDestroyWindow ran before the SDL motion queue drained.
     */
    clearPointerStateForWindow(window);

    /* Tear down any GLX/EGL surface bound to this drawable. The GLX layer is
     * optional (GLX=0 compiles src/glx.c out), so this is a registered
     * function-pointer hook: src/glx.c sets it from a constructor when built,
     * and it stays NULL (call skipped) otherwise.
     */
    if (glxDrawableDestroyedHook)
        glxDrawableDestroyedHook(window);

    /* The children are gone; empty the list now so a present pass that runs
     * before this window leaves its parent never walks into them.
     */
    freeArray(&windowStruct->children);

    /* The window's colormap is not freed: the window never owns it (see
     * createWindowImpl), and a client may still use or free it.
     *
     * The present resources are bound to sdlWindow, so they go before
     * SDL_DestroyWindow below. The SCREEN-owned backing sdlTexture (destroyed
     * right after) is unrelated to presentRenderer.
     */
    releaseWindowPresentResources(windowStruct);
    destroyWindowRenderer(windowStruct->sdlRenderer);
    if (windowStruct->sdlTexture) {
        renderStatsTextureRelease(windowStruct->sdlTextureBytes);
        windowStruct->sdlTextureBytes = 0;
        SDL_DestroyTexture(windowStruct->sdlTexture);
    }

    /* GLX offscreen-composite scratch (destroyed before the top-level renderer
     * that owns the staging texture, since children tear down before parents).
     */
    if (windowStruct->glxCompositeTexture)
        SDL_DestroyTexture(windowStruct->glxCompositeTexture);

#ifdef __EMSCRIPTEN__
    /* Wasm single-canvas borrow model: a later top-level may still be aliasing
     * this window's SDL_Window (borrowedSdlWindow). The owner-teardown below
     * would destroy the canvas and leave that borrower with a dangling
     * sdlWindow, so first hand the shared canvas to a still-mapped borrower,
     * mirroring the unmap-path transfer in unrealizeTopLevelWindow. Nulling
     * sdlWindow here makes the teardown block skip SDL_DestroyWindow, keeping
     * the canvas alive for the heir; the heir recomposites from its backing.
     */
    if (windowStruct->sdlWindow && !windowStruct->borrowedSdlWindow &&
        SCREEN_WINDOW != None) {
        SDL_Window *shared = windowStruct->sdlWindow;
        Window *screenChildren = GET_CHILDREN(SCREEN_WINDOW);
        size_t childCount = GET_WINDOW_STRUCT(SCREEN_WINDOW)->children.length;
        for (size_t k = 0; k < childCount; k++) {
            Window sibling = screenChildren[k];
            if (sibling == window || !IS_TYPE(sibling, WINDOW))
                continue;
            WindowStruct *heir = GET_WINDOW_STRUCT(sibling);

            /* Skip override-redirect popups: a popup cannot be the canvas host,
             * so only a regular top-level inherits.
             */
            if (!heir || !heir->borrowedSdlWindow ||
                heir->sdlWindow != shared || heir->mapState != Mapped ||
                heir->overrideRedirect)
                continue;
            heir->borrowedSdlWindow = False;
            heir->presentUsesSoftware = True;
            heir->needsPresent = True;
            heir->fullyDirty = True;
            heir->hasPresented = False;
            registerWindowMapping(sibling, SDL_GetWindowID(shared));
            int heirW = 0, heirH = 0;
            SDL_GetWindowSize(shared, &heirW, &heirH);
            replayTargetOfferWindow(SDL_GetWindowID(shared), heir->x, heir->y,
                                    heirW, heirH);
            windowStruct->sdlWindow = NULL;
            windowStruct->borrowedSdlWindow = False;
            break;
        }
        if (windowStruct->sdlWindow) {
            /* No regular top-level inherited the canvas, so it is destroyed by
             * the teardown below. Detach any remaining borrower (an
             * override-redirect popup) first so it does not keep a dangling
             * alias; a hostless popup just stops presenting until realized
             * again.
             */
            for (size_t k = 0; k < childCount; k++) {
                Window sibling = screenChildren[k];
                if (sibling == window || !IS_TYPE(sibling, WINDOW))
                    continue;
                WindowStruct *b = GET_WINDOW_STRUCT(sibling);
                if (b && b->borrowedSdlWindow && b->sdlWindow == shared) {
                    b->sdlWindow = NULL;
                    b->borrowedSdlWindow = False;
                    b->needsPresent = False;
                    b->hasPresented = False;
                }
            }
        }
    }
#endif

    if (windowStruct->sdlWindow && !windowStruct->borrowedSdlWindow) {
#ifndef LIBX11_COMPAT_SDL3
        SDL_Rect closedRect = {windowStruct->x, windowStruct->y,
                               clampToIntRange((int64_t) windowStruct->w),
                               clampToIntRange((int64_t) windowStruct->h)};
#endif
#if SDL_VERSION_ATLEAST(2, 0, 5)

        /* Detach any live modal-for binding so the host WM does not keep
         * blocking the parent shell once this child is gone. SDL_DestroyWindow
         * cleans up child resources but parent state on some platforms
         * (Wayland, X11/xdg-popup) is observably stickier.
         */
        if (windowStruct->deferredTransientApplied) {
            SDL_SetWindowModalFor(windowStruct->sdlWindow, NULL);
            windowStruct->deferredTransientApplied = False;
        }
#endif
        replayTargetForgetWindow(SDL_GetWindowID(windowStruct->sdlWindow));
        SDL_DestroyWindow(windowStruct->sdlWindow);
#ifdef __EMSCRIPTEN__
        restoreMappedCanvasAfterDestroy(window);
#endif
        windowStruct->sdlWindow = NULL;
#ifndef LIBX11_COMPAT_SDL3

        /* This top-level's SDL window is gone; repaint whatever it covered so
         * its pixels do not linger on the siblings below, matching the
         * XUnmapWindow teardown. XDestroyWindow (Motif closes an editor window
         * this way) never routes through unmapWindowInternal, and Xvnc delivers
         * the uncovered siblings no Expose, so without this the closed window's
         * pixels stay as residue. sdlWindow is nulled above so the present pass
         * skips this now-torn-down window while it briefly stays in the screen
         * child list. Gate on freeParentData, which is set only for a genuine
         * client destroy (XDestroyWindow, XDestroySubwindows): the recursion
         * into child widgets and the XCloseDisplay screen teardown pass False,
         * and repainting there would present siblings that are themselves about
         * to be destroyed, once per closing window (O(n^2) over the teardown).
         */
        if (freeParentData) {
            repaintTopLevelsOverlappingRect(window, closedRect);
            drawWindowDataToScreen();
        }
#endif
    }
    windowStruct->sdlWindow = NULL;
    windowStruct->borrowedSdlWindow = False;
    deleteWindowMapping(window);
    if (!windowStruct->internal)
        postEvent(display, window, DestroyNotify);
    if (freeParentData)
        removeChildFromParent(window);

    /* Hold the regions live through removeChildFromParent's invalidation walk;
     * the storage release finis them right before the free.
     */
    freeWindowStructStorage(windowStruct);
    SET_XID_VALUE(window, NULL);
    SET_XID_TYPE(window, CLOSED_WINDOW);
}

/* Neither addChildToWindow nor insertChildIntoWindow invalidates the
 * sibling-occlusion cache. Current callers are safe: XCreateWindow attaches a
 * brand-new Unmapped child (no occlusion contribution until XMapWindow runs),
 * and XReparentWindow's failure-rollback re-adds to the old parent which
 * removeChildFromParent already invalidated. A future caller that attaches a
 * Mapped child must call invalidateVisibleRegionForTopLevel(child) after the
 * attach succeeds, or the new siblings' cached visible regions will be stale.
 */
Bool addChildToWindow(Window parent, Window child)
{
    if (findInArray(&GET_WINDOW_STRUCT(parent)->children, (void *) child) >=
        0) {
        return False;
    }
    if (insertArray(&GET_WINDOW_STRUCT(parent)->children, (void *) child)) {
        GET_WINDOW_STRUCT(child)->parent = parent;
        return True;
    }
    return False;
}

Bool insertChildIntoWindow(Window parent, Window child, size_t index)
{
    Array *children = &GET_WINDOW_STRUCT(parent)->children;
    if (findInArray(children, (void *) child) >= 0)
        return False;
    if (!insertArray(children, (void *) child))
        return False;
    if (index >= children->length)
        index = children->length - 1;
    if (index + 1 < children->length) {
        memmove(&children->array[index + 1], &children->array[index],
                sizeof(void *) * (children->length - index - 1));
        children->array[index] = (void *) child;
    }
    GET_WINDOW_STRUCT(child)->parent = parent;
    return True;
}

Bool isParent(Window window1, Window window2)
{
    Window parent = GET_PARENT(window2);
    while (parent != None) {
        if (parent == window1)
            return True;
        parent = GET_PARENT(parent);
    }
    return False;
}

Bool isWindowEffectivelyViewable(Window window)
{
    if (window == None || !IS_TYPE(window, WINDOW))
        return False;
    if (GET_WINDOW_STRUCT(window)->mapState == UnMapped)
        return False;
    Window parent = GET_PARENT(window);
    while (parent != None) {
        if (GET_WINDOW_STRUCT(parent)->mapState == UnMapped)
            return False;
        parent = GET_PARENT(parent);
    }
    return True;
}

Bool windowKeepsPixels(Window window)
{
    if (window == None || !IS_TYPE(window, WINDOW))
        return False;
    for (; window != None; window = GET_PARENT(window)) {
        /* A client's own unmap takes the SDL window away. */
        if (GET_WINDOW_STRUCT(window)->mapState == UnMapped &&
            !IS_MAPPED_TOP_LEVEL_WINDOW(window))
            return False;
    }
    return True;
}

WindowProperty *findProperty(Array *properties, Atom property, size_t *index)
{
    size_t i;
    WindowProperty **windowProperties = (WindowProperty **) properties->array;
    for (i = 0; i < properties->length; i++) {
        if (windowProperties[i]->property == property) {
            if (index)
                *index = i;
            return windowProperties[i];
        }
    }
    return NULL;
}

Bool moveChildToIndex(Window window, size_t targetIndex)
{
    if (window == SCREEN_WINDOW)
        return False;
    Window parent = GET_PARENT(window);
    if (parent == None)
        return False;
    Array *children = &GET_WINDOW_STRUCT(parent)->children;
    ssize_t index = findInArray(children, (void *) window);
    if (index < 0)
        return False;
    if (targetIndex >= children->length)
        targetIndex = children->length - 1;
    if ((size_t) index == targetIndex)
        return True;
    removeArray(children, (size_t) index, True);
    if (targetIndex > children->length)
        targetIndex = children->length;
    if (targetIndex < children->length) {
        memmove(&children->array[targetIndex + 1],
                &children->array[targetIndex],
                sizeof(void *) * (children->length - targetIndex));
    }
    children->array[targetIndex] = (void *) window;
    children->length++;
    invalidateVisibleRegionForTopLevel(window);
    return True;
}

typedef struct {
    Window window;
    pixman_region32_t before;
} RestackExposureSnapshot;

static Window getTopLevelForWindow(Window window)
{
    Window top = window;
    while (top != None && top != SCREEN_WINDOW && !IS_TOP_LEVEL(top))
        top = GET_PARENT(top);
    if (top == None || top == SCREEN_WINDOW)
        return None;
    return top;
}

static void freeRestackExposureSnapshots(Array *snapshots)
{
    for (size_t i = 0; i < snapshots->length; i++) {
        RestackExposureSnapshot *snapshot = snapshots->array[i];
        pixman_region32_fini(&snapshot->before);
        free(snapshot);
    }
    freeArray(snapshots);
}

static Bool appendRestackExposureSnapshot(Array *snapshots, Window window)
{
    RestackExposureSnapshot *snapshot = malloc(sizeof(*snapshot));
    if (!snapshot)
        return False;
    snapshot->window = window;
    computeVisibleRegion(window, &snapshot->before);
    if (!insertArray(snapshots, snapshot)) {
        pixman_region32_fini(&snapshot->before);
        free(snapshot);
        return False;
    }
    return True;
}

static Bool collectRestackExposureSnapshots(Array *snapshots, Window window)
{
    if (window == None || !IS_TYPE(window, WINDOW))
        return True;

    WindowStruct *windowStruct = GET_WINDOW_STRUCT(window);
    if (!windowStruct->inputOnly && isWindowEffectivelyViewable(window) &&
        !appendRestackExposureSnapshot(snapshots, window)) {
        return False;
    }

    Window *children = GET_CHILDREN(window);
    for (size_t i = 0; i < windowStruct->children.length; i++) {
        if (!collectRestackExposureSnapshots(snapshots, children[i]))
            return False;
    }
    return True;
}

static void postFullExposeForMappedSubtree(Display *display, Window window)
{
    if (window == None || !IS_TYPE(window, WINDOW))
        return;

    WindowStruct *windowStruct = GET_WINDOW_STRUCT(window);
    if (!windowStruct->inputOnly && isWindowEffectivelyViewable(window)) {
        SDL_Rect full = {0, 0, (int) windowStruct->w, (int) windowStruct->h};
        postEvent(display, window, Expose, &full, (size_t) 0);
    }

    Window *children = GET_CHILDREN(window);
    for (size_t i = 0; i < windowStruct->children.length; i++)
        postFullExposeForMappedSubtree(display, children[i]);
}

static void postRestackExposureDiffs(Display *display, Array *snapshots)
{
    for (size_t i = 0; i < snapshots->length; i++) {
        RestackExposureSnapshot *snapshot = snapshots->array[i];
        pixman_region32_t after;
        pixman_region32_t exposed;
        computeVisibleRegion(snapshot->window, &after);
        pixman_region32_init(&exposed);
        pixman_region32_subtract(&exposed, &after, &snapshot->before);

        int rectCount = 0;
        pixman_box32_t *boxes =
            pixman_region32_rectangles(&exposed, &rectCount);
        for (int j = rectCount; j-- > 0;) {
            SDL_Rect rect = boxRect(&boxes[j]);
            if (rect.w > 0 && rect.h > 0)
                postEvent(display, snapshot->window, Expose, &rect, (size_t) j);
        }

        pixman_region32_fini(&exposed);
        pixman_region32_fini(&after);
    }
}

Bool moveChildToIndexAndExpose(Display *display,
                               Window window,
                               size_t targetIndex)
{
    if (window == SCREEN_WINDOW)
        return False;
    Window parent = GET_PARENT(window);
    if (parent == None)
        return False;

    Array *children = &GET_WINDOW_STRUCT(parent)->children;
    ssize_t index = findInArray(children, (void *) window);
    if (index < 0)
        return False;
    if (targetIndex >= children->length)
        targetIndex = children->length - 1;
    if ((size_t) index == targetIndex)
        return True;

    Window top = getTopLevelForWindow(window);
    Array snapshots;
    Bool haveSnapshots = False;
    if (display && top != None && initArray(&snapshots, 0)) {
        haveSnapshots = collectRestackExposureSnapshots(&snapshots, top);
        if (!haveSnapshots)
            freeRestackExposureSnapshots(&snapshots);
    }

    Bool moved = moveChildToIndex(window, targetIndex);
    if (!moved) {
        if (haveSnapshots)
            freeRestackExposureSnapshots(&snapshots);
        return False;
    }

    if (display && top != None) {
        if (haveSnapshots) {
            postRestackExposureDiffs(display, &snapshots);
            freeRestackExposureSnapshots(&snapshots);
        } else {
            postFullExposeForMappedSubtree(display, top);
        }
    }
    return True;
}

/* Returns True when the geometric rectangles of a and b overlap. Endpoints are
 * computed in int64_t so x + w cannot overflow when the window struct holds
 * extreme coordinates or dimensions.
 */
Bool windowsOverlap(Window a, Window b)
{
    WindowStruct *sa = GET_WINDOW_STRUCT(a);
    WindowStruct *sb = GET_WINDOW_STRUCT(b);
    int64_t ax2 = (int64_t) sa->x + (int64_t) sa->w;
    int64_t ay2 = (int64_t) sa->y + (int64_t) sa->h;
    int64_t bx2 = (int64_t) sb->x + (int64_t) sb->w;
    int64_t by2 = (int64_t) sb->y + (int64_t) sb->h;
    return (int64_t) sa->x < bx2 && (int64_t) sb->x < ax2 &&
           (int64_t) sa->y < by2 && (int64_t) sb->y < ay2;
}

static Bool shapeMaskPixelActive(SDL_Surface *mask, int x, int y)
{
    if (!mask || x < 0 || y < 0 || x >= mask->w || y >= mask->h)
        return False;
    Uint32 pixel = getPixel(mask, (unsigned int) x, (unsigned int) y);
    Uint8 r = 0, g = 0, b = 0;
    SDL_GetRGB(pixel, XC_SURFACE_FORMAT(mask), &r, &g, &b);
    return r || g || b;
}

void shapeMaskInit(ShapeMask *shape)
{
    shape->mask = NULL;
    pixman_region32_init(&shape->region);
    shape->offsetX = 0;
    shape->offsetY = 0;
}

void shapeMaskInstall(ShapeMask *shape,
                      SDL_Surface *mask,
                      pixman_region32_t *region,
                      int offsetX,
                      int offsetY)
{
    if (shape->mask)
        SDL_FreeSurface(shape->mask);
    pixman_region32_fini(&shape->region);
    shape->mask = mask;
    shape->region = *region;
    shape->offsetX = mask ? offsetX : 0;
    shape->offsetY = mask ? offsetY : 0;
}

void shapeMaskMove(ShapeMask *shape, int offsetX, int offsetY)
{
    shape->offsetX = offsetX;
    shape->offsetY = offsetY;
}

void shapeMaskFree(ShapeMask *shape)
{
    if (shape->mask)
        SDL_FreeSurface(shape->mask);
    shape->mask = NULL;
    pixman_region32_fini(&shape->region);
}

/* The colour bits of a pixel of a mask the library made itself, or 0 when the
 * surface is of another layout and pixels must be read one at a time.
 */
Uint32 standardMaskBits(SDL_Surface *mask)
{
    XcPixelFormat format = XC_SURFACE_FORMAT(mask);
    if (XC_SURFACE_BYTESPERPIXEL(mask) != 4 || mask->pitch % 4 != 0 ||
        SDL_MapRGBA(format, 255, 0, 0, 0) != DEFAULT_RED_MASK ||
        SDL_MapRGBA(format, 0, 255, 0, 0) != DEFAULT_GREEN_MASK ||
        SDL_MapRGBA(format, 0, 0, 255, 0) != DEFAULT_BLUE_MASK)
        return 0;
    return DEFAULT_RED_MASK | DEFAULT_GREEN_MASK | DEFAULT_BLUE_MASK;
}

/* The active pixels of a shape mask as a region in mask coordinates, read once
 * when the mask is installed. Each run of a row is one box.
 *
 * Returns False when out of memory, leaving out empty.
 */
Bool initShapeMaskRegion(SDL_Surface *mask, pixman_region32_t *out)
{
    pixman_region32_init(out);
    const Uint32 bits = standardMaskBits(mask);
    const Uint32 *row = NULL;
#define MASK_ACTIVE(px) \
    (row ? (row[px] & bits) != 0 : shapeMaskPixelActive(mask, (px), y))
    pixman_box32_t *boxes = NULL;
    size_t count = 0, capacity = 0;
    size_t above = 0; /* first box of the previous row with new runs */
    for (int y = 0; y < mask->h; y++) {
        size_t rowStart = count;
        int x = 0;
        row = bits ? (const Uint32 *) ((const Uint8 *) mask->pixels +
                                       (size_t) y * (size_t) mask->pitch)
                   : NULL;
        while (x < mask->w) {
            while (x < mask->w && !MASK_ACTIVE(x))
                x++;
            int start = x;
            while (x < mask->w && MASK_ACTIVE(x))
                x++;
            if (x == start)
                continue;
            if (count == capacity) {
                size_t grown = capacity ? capacity * 2 : 64;
                pixman_box32_t *bigger =
                    grown <= INT_MAX && grown <= SIZE_MAX / sizeof(*boxes)
                        ? realloc(boxes, grown * sizeof(*boxes))
                        : NULL;
                if (!bigger) {
                    free(boxes);
                    return False;
                }
                boxes = bigger;
                capacity = grown;
            }
            boxes[count++] = (pixman_box32_t) {start, y, x, y + 1};
        }

        /* A row with the runs of the one above only makes it taller. */
        size_t runs = count - rowStart;
        Bool same = runs > 0 && rowStart - above == runs;
        for (size_t i = 0; same && i < runs; i++)
            same = boxes[above + i].x1 == boxes[rowStart + i].x1 &&
                   boxes[above + i].x2 == boxes[rowStart + i].x2 &&
                   boxes[above + i].y2 == y;
        if (same) {
            for (size_t i = 0; i < runs; i++)
                boxes[above + i].y2++;
            count = rowStart;
        } else {
            above = rowStart;
        }
    }
    Bool ok = pixman_region32_init_rects(out, boxes, (int) count);
    free(boxes);
    return ok;
#undef MASK_ACTIVE
}

Bool regionCutMoved(const pixman_region32_t *region,
                    const pixman_box32_t *within,
                    int64_t baseX,
                    int64_t baseY,
                    pixman_region32_t *out)
{
    const int64_t left = within->x1 - baseX, right = within->x2 - baseX;
    const int64_t top = within->y1 - baseY, bottom = within->y2 - baseY;
    int count = 0;
    const pixman_box32_t *source =
        pixman_region32_rectangles((pixman_region32_t *) region, &count);
    int first = 0, end = count;
    while (first < end) { /* the first box reaching below top */
        int middle = first + (end - first) / 2;
        if (source[middle].y2 > top)
            end = middle;
        else
            first = middle + 1;
    }
    int last = count;
    for (int low = first; low < last;) { /* the first box starting at bottom */
        int middle = low + (last - low) / 2;
        if (source[middle].y1 >= bottom)
            last = middle;
        else
            low = middle + 1;
    }

    /* At most one box for each in the rows, so no growing. */
    enum { INLINE_BOXES = 16 };
    pixman_box32_t inlineBoxes[INLINE_BOXES], *boxes = inlineBoxes;
    if (last - first > INLINE_BOXES) {
        boxes = malloc((size_t) (last - first) * sizeof(*boxes));
        if (!boxes) {
            pixman_region32_init(out);
            return False;
        }
    }
    int used = 0;
    for (int i = first; i < last; i++) {
        if (source[i].x2 <= left || source[i].x1 >= right)
            continue;
        boxes[used++] = (pixman_box32_t) {
            (int) (MAX((int64_t) source[i].x1, left) + baseX),
            (int) (MAX((int64_t) source[i].y1, top) + baseY),
            (int) (MIN((int64_t) source[i].x2, right) + baseX),
            (int) (MIN((int64_t) source[i].y2, bottom) + baseY)};
    }
    Bool ok = pixman_region32_init_rects(out, boxes, used);
    if (boxes != inlineBoxes)
        free(boxes);
    return ok;
}

/* Cut region to the bounding and clip shapes of a window whose origin lies at
 * (originX, originY) in the region's coordinates.
 */
static void intersectShapesAt(const WindowStruct *windowStruct,
                              int64_t originX,
                              int64_t originY,
                              pixman_region32_t *region)
{
    struct {
        SDL_Surface *mask;
        const pixman_region32_t *shape;
        int x, y;
    } shapes[] = {
        {windowStruct->shapeBounding.mask, &windowStruct->shapeBounding.region,
         windowStruct->shapeBounding.offsetX,
         windowStruct->shapeBounding.offsetY},
        {windowStruct->shapeClip.mask, &windowStruct->shapeClip.region,
         windowStruct->shapeClip.offsetX, windowStruct->shapeClip.offsetY},
    };
    for (size_t i = 0; i < 2; i++) {
        if (!shapes[i].mask || !pixman_region32_not_empty(region))
            continue;
        pixman_region32_t shape;
        /* Out of memory draws nothing, and not outside the shape. */
        if (!regionCutMoved(shapes[i].shape, pixman_region32_extents(region),
                            originX + shapes[i].x, originY + shapes[i].y,
                            &shape)) {
            pixman_region32_clear(region);
            continue;
        }
        pixman_region32_intersect(region, region, &shape);
        pixman_region32_fini(&shape);
    }
}

void intersectWindowShape(Window window, pixman_region32_t *region)
{
    intersectShapesAt(GET_WINDOW_STRUCT(window), 0, 0, region);
}

/* See the declaration in window-internal.h for why the range guard exists. */
void regionInitRectSafe(pixman_region32_t *region,
                        int x,
                        int y,
                        unsigned int w,
                        unsigned int h)
{
    if (w == 0 || h == 0 || (int64_t) x + (int64_t) w > INT_MAX ||
        (int64_t) y + (int64_t) h > INT_MAX) {
        pixman_region32_init(region);
        return;
    }
    pixman_region32_init_rect(region, x, y, w, h);
}

/* Take a window's shape, at (rx, ry) in the frame of a winW x winH window, out
 * of region. Unmapped and InputOnly windows hide nothing. A shape only counts
 * within its window. The math is 64-bit, so a huge or far-away occluder cannot
 * overflow before it is cut to the frame.
 */
static void subtractOccluder(pixman_region32_t *region,
                             WindowStruct *occluder,
                             int64_t rx,
                             int64_t ry,
                             unsigned int winW,
                             unsigned int winH)
{
    if (occluder->mapState == UnMapped || occluder->inputOnly)
        return;
    int64_t x1 = MAX(rx, 0), y1 = MAX(ry, 0);
    int64_t x2 = MIN(rx + (int64_t) occluder->w, (int64_t) winW);
    int64_t y2 = MIN(ry + (int64_t) occluder->h, (int64_t) winH);
    if (x1 >= x2 || y1 >= y2)
        return;
    pixman_box32_t frame = {clampToInt(x1), clampToInt(y1), clampToInt(x2),
                            clampToInt(y2)};
    pixman_region32_t covered;
    if (occluder->shapeBounding.mask) {
        if (!regionCutMoved(&occluder->shapeBounding.region, &frame,
                            rx + occluder->shapeBounding.offsetX,
                            ry + occluder->shapeBounding.offsetY, &covered))
            return;
    } else
        pixman_region32_init_rect(&covered, frame.x1, frame.y1,
                                  (unsigned int) (frame.x2 - frame.x1),
                                  (unsigned int) (frame.y2 - frame.y1));
    pixman_region32_subtract(region, region, &covered);
    pixman_region32_fini(&covered);
}

/* Build the sibling-occlusion region for "window" in window-local coords.
 * Starts from the full (0,0,w,h) frame and subtracts each higher sibling
 * encountered while walking up the ancestor chain, translated into the window's
 * coordinate frame. Walks stop at SCREEN_WINDOW: sibling top-levels are
 * arbitrated by the host compositor, not by X clipping. The caller must NOT
 * have previously initialized *out: this function calls
 * pixman_region32_init_rect on it.
 */
void computeVisibleRegion(Window window, pixman_region32_t *out)
{
    if (window == None || window == SCREEN_WINDOW || !IS_TYPE(window, WINDOW)) {
        pixman_region32_init(out);
        return;
    }
    WindowStruct *windowStruct = GET_WINDOW_STRUCT(window);
    regionInitRectSafe(out, 0, 0, windowStruct->w, windowStruct->h);

    /* (winOX, winOY) holds the window's origin expressed in the current
     * ancestor's parent's coordinate frame. Initially that's just (window.x,
     * window.y) because the first level processed is window's own parent. Each
     * step up adds the just-visited ancestor's parent-relative origin so the
     * invariant holds for the grandparent's frame next. Coordinates accumulate
     * in int64_t so a deep ancestor chain or hostile XConfigureWindow inputs
     * cannot trip signed-int overflow before pixman sees the rect.
     */
    int64_t winOX = (int64_t) windowStruct->x,
            winOY = (int64_t) windowStruct->y;
    Window cur = window;
    while (cur != SCREEN_WINDOW) {
        Window parent = GET_PARENT(cur);
        if (parent == None || parent == SCREEN_WINDOW)
            break;
        WindowStruct *parentStruct = GET_WINDOW_STRUCT(parent);
        Window *children = (Window *) parentStruct->children.array;
        ssize_t curIndex = findInArray(&parentStruct->children, (void *) cur);
        if (curIndex < 0)
            break;

        for (size_t i = (size_t) (curIndex + 1);
             i < parentStruct->children.length; i++) {
            Window sibling = children[i];
            if (sibling == None || !IS_TYPE(sibling, WINDOW))
                continue;

            WindowStruct *siblingStruct = GET_WINDOW_STRUCT(sibling);
            subtractOccluder(out, siblingStruct,
                             (int64_t) siblingStruct->x - winOX,
                             (int64_t) siblingStruct->y - winOY,
                             windowStruct->w, windowStruct->h);
        }

        /* A window is cut to the shapes of its ancestors too. The parent's
         * origin lies at minus the window's own in the window's frame.
         */
        intersectShapesAt(parentStruct, -winOX, -winOY, out);

        winOX += (int64_t) parentStruct->x;
        winOY += (int64_t) parentStruct->y;
        cur = parent;
    }
}

const pixman_region32_t *ensureVisibleRegion(Window window)
{
    if (window == None || !IS_TYPE(window, WINDOW))
        return NULL;
    WindowStruct *windowStruct = GET_WINDOW_STRUCT(window);
    if (windowStruct->visibleRegionValid)
        return &windowStruct->visibleRegion;
    pixman_region32_fini(&windowStruct->visibleRegion);
    computeVisibleRegion(window, &windowStruct->visibleRegion);
    windowStruct->visibleRegionValid = True;
    return &windowStruct->visibleRegion;
}

void computeUnobscuredRegion(Window window,
                             Window exceptChild,
                             const SDL_Rect *within,
                             pixman_region32_t *out)
{
    pixman_region32_init(out);
    const pixman_region32_t *visible = ensureVisibleRegion(window);
    if (!visible)
        return;
    if (within)
        pixman_region32_intersect_rect(
            out, (pixman_region32_t *) visible, within->x, within->y,
            (unsigned int) within->w, (unsigned int) within->h);
    else
        pixman_region32_copy(out, (pixman_region32_t *) visible);
    WindowStruct *windowStruct = GET_WINDOW_STRUCT(window);
    Window *children = GET_CHILDREN(window);
    for (size_t i = 0; i < windowStruct->children.length; i++) {
        if (children[i] == None || children[i] == exceptChild ||
            !IS_TYPE(children[i], WINDOW))
            continue;
        WindowStruct *child = GET_WINDOW_STRUCT(children[i]);
        subtractOccluder(out, child, child->x, child->y, windowStruct->w,
                         windowStruct->h);
    }
}

const pixman_region32_t *ensureUnobscuredRegion(Window window)
{
    if (window == None || !IS_TYPE(window, WINDOW))
        return NULL;
    WindowStruct *windowStruct = GET_WINDOW_STRUCT(window);
    if (!windowStruct->unobscuredRegionValid) {
        pixman_region32_fini(&windowStruct->unobscuredRegion);
        computeUnobscuredRegion(window, None, NULL,
                                &windowStruct->unobscuredRegion);
        windowStruct->unobscuredRegionValid = True;
    }
    return &windowStruct->unobscuredRegion;
}

static void invalidateVisibleRegionSubtree(Window window)
{
    if (window == None || !IS_TYPE(window, WINDOW))
        return;
    WindowStruct *windowStruct = GET_WINDOW_STRUCT(window);
    windowStruct->visibleRegionValid = False;
    windowStruct->unobscuredRegionValid = False;
    Window *children = (Window *) windowStruct->children.array;
    for (size_t i = 0; i < windowStruct->children.length; i++)
        invalidateVisibleRegionSubtree(children[i]);
}

/* A move, resize, restack, or map-state change on "window" can shift the
 * visible region of anything beneath the nearest top-level ancestor: lower
 * siblings change occlusion, descendants inherit the cut, and ancestors only
 * matter if "window" was itself a covering sibling on one of them. Invalidating
 * the full top-level subtree keeps the rule trivial; the recompute on next
 * consult is bounded by sibling depth and runs lazily on demand.
 */
void invalidateVisibleRegionForTopLevel(Window window)
{
    if (window == None || !IS_TYPE(window, WINDOW))
        return;
    Window top = window;
    while (top != None && top != SCREEN_WINDOW && !IS_TOP_LEVEL(top))
        top = GET_PARENT(top);
    if (top == None || top == SCREEN_WINDOW)
        return;
    invalidateVisibleRegionSubtree(top);
}

/* TopIf/BottomIf/Opposite are conditional restacks. "Occludes" means an upper
 * sibling overlaps window; "occluded by" means a lower sibling overlaps window.
 * An unconditional raise/lower would violate the Xlib spec when no overlap is
 * present.
 */
static Bool hasOccludingSiblingAbove(Array *children, size_t index)
{
    Window window = (Window) children->array[index];
    for (size_t i = index + 1; i < children->length; i++) {
        if (windowsOverlap(window, (Window) children->array[i]))
            return True;
    }
    return False;
}

static Bool hasOccludedSiblingBelow(Array *children, size_t index)
{
    Window window = (Window) children->array[index];
    for (size_t i = 0; i < index; i++) {
        if (windowsOverlap(window, (Window) children->array[i]))
            return True;
    }
    return False;
}

static Bool restackWindow(Display *display,
                          Window window,
                          unsigned long value_mask,
                          XWindowChanges *values)
{
    (void) display;
    if (!HAS_VALUE(value_mask, CWStackMode))
        return True;
    Window parent = GET_PARENT(window);
    if (parent == None)
        return True;

    Array *children = &GET_WINDOW_STRUCT(parent)->children;
    ssize_t index = findInArray(children, (void *) window);
    if (index < 0)
        return False;

    int mode = values->stack_mode;
    if (HAS_VALUE(value_mask, CWSibling)) {
        TYPE_CHECK(values->sibling, WINDOW, display, False);
        if (GET_PARENT(values->sibling) != parent ||
            values->sibling == window) {
            handleError(0, display, window, 0, BadMatch, 0);
            return False;
        }
        ssize_t siblingIndex = findInArray(children, (void *) values->sibling);
        if (siblingIndex < 0)
            return False;
        size_t target = (size_t) siblingIndex;
        if (mode == Above)
            target++;
        if (mode == Above || mode == Below) {
            if ((size_t) index < target)
                target--;
            return moveChildToIndexAndExpose(display, window, target);
        }
        Bool overlap = windowsOverlap(window, values->sibling);
        Bool siblingAbove = siblingIndex > index;
        if (mode == TopIf && overlap && siblingAbove)
            return moveChildToIndexAndExpose(display, window,
                                             children->length - 1);
        if (mode == BottomIf && overlap && !siblingAbove)
            return moveChildToIndexAndExpose(display, window, 0);
        if (mode == Opposite && overlap)
            return moveChildToIndexAndExpose(
                display, window, siblingAbove ? children->length - 1 : 0);
        if (mode == TopIf || mode == BottomIf || mode == Opposite)
            return True;
        handleError(0, display, window, 0, BadValue, 0);
        return False;
    }

    size_t idx = (size_t) index;
    switch (mode) {
    case Above:
        return moveChildToIndexAndExpose(display, window, children->length - 1);
    case Below:
        return moveChildToIndexAndExpose(display, window, 0);
    case TopIf:
        if (hasOccludingSiblingAbove(children, idx))
            return moveChildToIndexAndExpose(display, window,
                                             children->length - 1);
        return True;
    case BottomIf:
        if (hasOccludedSiblingBelow(children, idx))
            return moveChildToIndexAndExpose(display, window, 0);
        return True;
    case Opposite:
        if (hasOccludingSiblingAbove(children, idx))
            return moveChildToIndexAndExpose(display, window,
                                             children->length - 1);
        if (hasOccludedSiblingBelow(children, idx))
            return moveChildToIndexAndExpose(display, window, 0);
        return True;
    default:
        handleError(0, display, window, 0, BadValue, 0);
        return False;
    }
}

typedef struct {
    SDL_Surface *surface;
    SDL_Rect dst;
} MovedWindowSnapshot;

static Bool parentRectToTop(Window parent, SDL_Rect *rect, Window *top)
{
    Window window = parent;
    while (window != None && window != SCREEN_WINDOW) {
        if (IS_MAPPED_TOP_LEVEL_WINDOW(window)) {
            *top = window;
            return True;
        }
        int x = 0, y = 0;
        GET_WINDOW_POS(window, x, y);
        rect->x += x;
        rect->y += y;
        window = GET_PARENT(window);
    }
    return False;
}

static MovedWindowSnapshot snapshotMovedWindow(Window window,
                                               int oldX,
                                               int oldY,
                                               int oldWidth,
                                               int oldHeight)
{
    MovedWindowSnapshot snapshot = {0};
    Window parent = GET_PARENT(window);
    if (parent == None || IS_INPUT_ONLY(window) ||
        GET_WINDOW_STRUCT(window)->mapState == UnMapped ||
        GET_WINDOW_STRUCT(parent)->mapState == UnMapped)
        return snapshot;

    SDL_Rect oldRect = {oldX, oldY, oldWidth, oldHeight};
    SDL_Rect parentBounds = {0, 0, 0, 0};
    GET_WINDOW_DIMS(parent, parentBounds.w, parentBounds.h);
    SDL_Rect visible;
    if (!SDL_IntersectRect(&oldRect, &parentBounds, &visible))
        return snapshot;

    /* Only relocate pixels when the child sits fully inside its parent at the
     * old position. A clip against parentBounds means the snapshot would miss
     * the off-parent slice, and because the caller skips the post-move backing
     * clear whenever a snapshot is restored, that newly-visible slice would
     * keep stale pixels until the client repaints. Fall back to clear+expose
     * there.
     */
    if (visible.w != oldWidth || visible.h != oldHeight)
        return snapshot;

    snapshot.dst =
        (SDL_Rect) {visible.x - oldX, visible.y - oldY, visible.w, visible.h};
    const pixman_region32_t *visibleRegion = ensureVisibleRegion(window);
    pixman_box32_t dstBox = {
        snapshot.dst.x,
        snapshot.dst.y,
        snapshot.dst.x + snapshot.dst.w,
        snapshot.dst.y + snapshot.dst.h,
    };
    if (pixman_region32_contains_rectangle(visibleRegion, &dstBox) !=
        PIXMAN_REGION_IN)
        return (MovedWindowSnapshot) {0};

    Window top = None;
    if (!parentRectToTop(parent, &visible, &top))
        return snapshot;

    SDL_Renderer *topRenderer = getWindowRenderer(top);
    snapshot.surface = getRenderSurfaceRect(topRenderer, &visible);
    return snapshot;
}

static Bool restoreMovedWindowSnapshot(Window window,
                                       MovedWindowSnapshot *snapshot)
{
    if (!snapshot->surface)
        return False;

    SDL_Renderer *renderer = getWindowRenderer(window);
    SDL_Texture *texture =
        renderer ? SDL_CreateTextureFromSurface(renderer, snapshot->surface)
                 : NULL;
    SDL_FreeSurface(snapshot->surface);
    snapshot->surface = NULL;
    if (!texture)
        return False;

    /* Only what is visible at the new place takes the old pixels: the rest
     * belongs to an ancestor or a sibling that the child's own pixels must not
     * paint over.
     */
    Bool restored = True;
    SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_NONE);
    pixman_region32_t cut;
    pixman_region32_init(&cut);
    pixman_box32_t dstBox = {
        snapshot->dst.x,
        snapshot->dst.y,
        snapshot->dst.x + snapshot->dst.w,
        snapshot->dst.y + snapshot->dst.h,
    };
    pixman_region32_t dstRegion;
    pixman_region32_init_rect(&dstRegion, dstBox.x1, dstBox.y1,
                              (unsigned) snapshot->dst.w,
                              (unsigned) snapshot->dst.h);
    const pixman_region32_t *visibleNow = ensureVisibleRegion(window);
    if (visibleNow)
        pixman_region32_intersect(&cut, &dstRegion, visibleNow);
    pixman_region32_fini(&dstRegion);
    int boxCount = 0;
    const pixman_box32_t *boxes = pixman_region32_rectangles(&cut, &boxCount);
    for (int i = 0; i < boxCount; i++) {
        SDL_Rect from = {boxes[i].x1 - snapshot->dst.x,
                         boxes[i].y1 - snapshot->dst.y,
                         boxes[i].x2 - boxes[i].x1, boxes[i].y2 - boxes[i].y1};
        SDL_Rect to = {boxes[i].x1, boxes[i].y1, from.w, from.h};
        if (SDL_RenderCopy(renderer, texture, &from, &to) != 0) {
            restored = False;
            break;
        }
    }
    pixman_region32_fini(&cut);
    if (restored) {
        invalidateSdlDrawStateCache();
        presentDrawableRectIfVisible(window, &snapshot->dst);
    }
    SDL_DestroyTexture(texture);
    return restored;
}

/* exceptChild is the window whose old footprint is being cleared when it MOVED:
 * it shares the parent backing, so its pre-move pixels linger there, and when
 * the new footprint overlaps the old one an ordinary XClearArea would protect
 * the child and leave that overlap as a ghost. The caller snapshots the child's
 * old pixels before this clear and restores them into the new footprint after
 * it. Pass None for a shrink-in-place, where the origin is unchanged: there the
 * smaller footprint is top-left aligned inside the old one and still holds
 * valid pixels, so the child must stay clipped and only the vacated L-shape is
 * cleared.
 */
static void postParentExposureForOldArea(Display *display,
                                         Window window,
                                         int oldX,
                                         int oldY,
                                         int oldWidth,
                                         int oldHeight,
                                         Window exceptChild)
{
    Window parent = GET_PARENT(window);
    if (parent == None || IS_INPUT_ONLY(parent) ||
        GET_WINDOW_STRUCT(parent)->mapState == UnMapped)
        return;

    compatClearWindowAreaExceptChild(
        display, parent, oldX, oldY, (unsigned int) oldWidth,
        (unsigned int) oldHeight, False, exceptChild);
    SDL_Rect exposed = {oldX, oldY, oldWidth, oldHeight};
    postExposeEvent(display, parent, &exposed, 1);
}

static void postMovedWindowExposure(Display *display,
                                    Window window,
                                    Bool clearBacking)
{
    Window parent = GET_PARENT(window);
    if (parent == None || IS_INPUT_ONLY(window) ||
        GET_WINDOW_STRUCT(window)->mapState == UnMapped ||
        GET_WINDOW_STRUCT(parent)->mapState == UnMapped) {
        return;
    }

    WindowStruct *windowStruct = GET_WINDOW_STRUCT(window);
    int x, y;
    GET_WINDOW_POS(window, x, y);
    SDL_Rect parentBounds = {0, 0, 0, 0};
    GET_WINDOW_DIMS(parent, parentBounds.w, parentBounds.h);
    SDL_Rect windowBounds = {
        .x = x,
        .y = y,
        .w = (int) windowStruct->w,
        .h = (int) windowStruct->h,
    };
    SDL_Rect visible;
    if (!SDL_IntersectRect(&windowBounds, &parentBounds, &visible))
        return;

    SDL_Rect expose = {
        .x = visible.x - x,
        .y = visible.y - y,
        .w = visible.w,
        .h = visible.h,
    };
    if (clearBacking) {
        XClearArea(display, window, expose.x, expose.y, (unsigned int) expose.w,
                   (unsigned int) expose.h, False);
    }
    postExposeEvent(display, window, &expose, 1);
}

Bool bitGravityIsTopLeftAnchored(int bitGravity)
{
    return bitGravity == NorthWestGravity || bitGravity == StaticGravity;
}

/* Returns True when it has already posted a full-window Expose for a mapped
 * top-level window, so the caller can skip its own redundant full-window
 * Expose. False otherwise (non-top-level, or the band-only top-left path where
 * the caller's full-window Expose is still wanted).
 */
static Bool postResizeExpose(Display *display,
                             Window window,
                             int oldWidth,
                             int oldHeight)
{
    WindowStruct *windowStruct = GET_WINDOW_STRUCT(window);
    if (windowStruct->inputOnly)
        return False;

    /* With ForgetGravity (the X default) the server discards all window
     * contents on a resize, so wipe the whole non-top-level window to
     * background before re-exposing it. A window that requested a retaining bit
     * gravity (e.g. StaticGravity, which xwpe sets on its cells) keeps its old
     * pixels: only the bands that newly appeared because a dimension grew need
     * a clean background, and the previously visible region must be left
     * intact. Wiping that retained region would blank content the client has
     * not yet repainted; during the macOS modal resize loop the client's
     * repaint lags a few frames, so that blank shows as a transient black
     * flash. Preserving it until the reflow lands both removes the flash and
     * matches real X11, which never erases the retained part of such a window
     * on resize.
     *
     * The band optimization below models a top-left anchor only: it assumes the
     * retained pixels stay pinned at (0,0) and the growth appears on the right
     * and bottom edges. That holds for NorthWestGravity and StaticGravity (the
     * only retaining gravity xwpe uses). Other anchors move the retained region
     * to a different corner/edge (NorthEastGravity keeps the top-right, so the
     * new band is on the left; CenterGravity splits both sides), and clearing
     * the right/bottom bands there would erase live pixels and leave the real
     * new band dirty. Rather than model every anchor, fall back to a
     * full-window clear for any bit gravity this path does not model: always
     * correct, just without the flash-avoidance optimization.
     */
    Bool clearWholeWindow =
        !bitGravityIsTopLeftAnchored(windowStruct->bitGravity);

    if (!IS_MAPPED_TOP_LEVEL_WINDOW(window)) {
        SDL_Rect fullWindow = {
            0,
            0,
            (int) windowStruct->w,
            (int) windowStruct->h,
        };
        if (clearWholeWindow) {
            XClearArea(display, window, 0, 0, (unsigned int) fullWindow.w,
                       (unsigned int) fullWindow.h, False);
        } else {
            if ((int) windowStruct->w > oldWidth) {
                XClearArea(display, window, oldWidth, 0,
                           (unsigned int) ((int) windowStruct->w - oldWidth),
                           windowStruct->h, False);
            }
            if ((int) windowStruct->h > oldHeight) {
                int width = MIN((int) windowStruct->w, oldWidth);
                XClearArea(display, window, 0, oldHeight, (unsigned int) width,
                           (unsigned int) ((int) windowStruct->h - oldHeight),
                           False);
            }
        }
        postExposeEvent(display, window, &fullWindow, 1);
        return False;
    }

    /* Mapped top-level: the growth-band exposure has the same top-left anchor
     * assumption as the band clear above, so for a bit gravity this path does
     * not model, expose the whole window instead of the right/bottom bands.
     */
    if (clearWholeWindow) {
        SDL_Rect fullWindow = {0, 0, (int) windowStruct->w,
                               (int) windowStruct->h};
        postExposeEvent(display, window, &fullWindow, 1);
        return True;
    }
    SDL_Rect rects[2];
    size_t count = 0;
    if ((int) windowStruct->w > oldWidth) {
        rects[count++] =
            (SDL_Rect) {oldWidth, 0, (int) windowStruct->w - oldWidth,
                        (int) windowStruct->h};
    }
    if ((int) windowStruct->h > oldHeight) {
        int width = MIN((int) windowStruct->w, oldWidth);
        rects[count++] =
            (SDL_Rect) {0, oldHeight, width, (int) windowStruct->h - oldHeight};
    }
    if (count > 0)
        postExposeEvent(display, window, rects, count);
    return False;
}

void freeWindowProperty(WindowProperty *property)
{
    if (!property)
        return;
    free(property->data);
    free(property);
}

void resizeWindowTexture(Window window)
{
    /* The backing is about to be recreated and re-cleared, dropping every
     * painted cell, so discard the stamps that tracked them.
     */
    flushTextStampsForWindow(window);
    WindowStruct *windowStruct = GET_WINDOW_STRUCT(window);
    if (!windowStruct->sdlTexture)
        return;
    SDL_Renderer *windowRenderer =
        GET_WINDOW_STRUCT(SCREEN_WINDOW)->sdlRenderer;
    if (!windowRenderer)
        return;

    /* Caller must record the new dimensions in windowStruct->w/h before
     * calling. The SDL window may not actually be the target size yet (resize
     * events may be faked in tests), so this function cannot re-query via
     * SDL_GetWindowSize here.
     */
    SDL_Texture *oldTexture = windowStruct->sdlTexture;
    SDL_Texture *newTexture = SDL_CreateTexture(
        windowRenderer, SDL_PIXELFORMAT_RGBA8888, SDL_TEXTUREACCESS_TARGET,
        (int) windowStruct->w, (int) windowStruct->h);
    if (!newTexture) {
        LOG("SDL_CreateTexture failed in %s for window 0x%08lx: %s\n", __func__,
            window, SDL_GetError());
        return;
    }

    /* The old backing stays alive and charged until the swap below, so the peak
     * sees both.
     */
    uint64_t oldBytes = windowStruct->sdlTextureBytes;
    uint64_t newBytes = renderStatsTextureCharge(newTexture);
    SDL_Texture *prevTarget = SDL_GetRenderTarget(windowRenderer);
    if (SDL_SetRenderTarget(windowRenderer, newTexture) != 0) {
        LOG("SDL_SetRenderTarget failed in %s: %s\n", __func__, SDL_GetError());
        renderStatsTextureRelease(newBytes);
        SDL_DestroyTexture(newTexture);
        return;
    }
    applySdlDrawState(windowRenderer, window, NULL,
                      windowBackgroundSource(window, NULL)->backgroundColor);
    SDL_RenderClear(windowRenderer);

    /* Carry the overlapping region of the previous backing into the new one
     * before the client repaints. On a live resize the client needs a few
     * frames to reflow and redraw at the new size, and during the macOS modal
     * resize loop it gets no events at all until the drag ends; without this
     * copy the freshly-cleared backing shows the background colour for those
     * frames, which reads as a flash during the drag and, if the client only
     * partially repaints afterward (e.g. an empty editor pane it never
     * redraws), a persistent grey area. Copying the common top-left region
     * keeps the last-good content on screen until the repaint lands.
     *
     * Skip the copy only for a bit gravity that RETAINS at a non-top-left
     * anchor (NorthEastGravity/CenterGravity/etc): there the top-left overlap
     * is semantically the wrong pixels, so discard and let the full Expose
     * repaint. ForgetGravity keeps no retained pixels by definition, so the
     * top-left copy is a harmless flash-avoidance (stale until repaint), not a
     * wrong-anchor artifact, and NorthWestGravity/StaticGravity pin at top-left
     * where it is exactly correct.
     */
    Bool retainingNonTopLeft =
        windowStruct->bitGravity != ForgetGravity &&
        !bitGravityIsTopLeftAnchored(windowStruct->bitGravity);
    int oldW = 0, oldH = 0;
    if (!retainingNonTopLeft &&
        SDL_QueryTexture(oldTexture, NULL, NULL, &oldW, &oldH) == 0 &&
        oldW > 0 && oldH > 0) {
        int copyW = oldW < (int) windowStruct->w ? oldW : (int) windowStruct->w;
        int copyH = oldH < (int) windowStruct->h ? oldH : (int) windowStruct->h;
        if (copyW > 0 && copyH > 0) {
            SDL_Rect overlap = {0, 0, copyW, copyH};
            /* SDL3 blends by default; a depth-32 window can hold zero alpha. */
            SDL_SetTextureBlendMode(oldTexture, SDL_BLENDMODE_NONE);
            SDL_RenderCopy(windowRenderer, oldTexture, &overlap, &overlap);
        }
    }
    windowStruct->sdlTexture = newTexture;
    windowStruct->sdlTextureBytes = newBytes;
    windowStruct->needsPresent = True;
    windowStruct->hasPresentRect = False;

    /* The old rects are stale relative to the new texture geometry. Drop them
     * and let fullyDirty force a single full-window readback on the next
     * present; that is cheaper than re-marking, and the present-success path in
     * drawWindowDataToScreen clears both fields together.
     */
    pixman_region32_clear(&windowStruct->dirty);
    windowStruct->fullyDirty = True;
    markWindowNeedsPresent(window);
    SDL_SetRenderTarget(windowRenderer,
                        prevTarget == oldTexture ? newTexture : prevTarget);
    renderStatsTextureRelease(oldBytes);
    SDL_DestroyTexture(oldTexture);
    invalidateSdlDrawStateCache();
}

Bool mergeWindowDrawables(Window parent, Window child)
{
    WindowStruct *childWindowStruct = GET_WINDOW_STRUCT(child);
    if (!childWindowStruct->sdlTexture)
        return True;
    SDL_Renderer *parentRenderer = getWindowRenderer(parent);
    if (childWindowStruct->sdlRenderer)
        SDL_RenderPresent(childWindowStruct->sdlRenderer);

    SDL_Rect destRect;
    GET_WINDOW_POS(child, destRect.x, destRect.y);
    GET_WINDOW_DIMS(child, destRect.w, destRect.h);
    /* SDL3 blends by default; a depth-32 window can hold zero alpha. */
    SDL_SetTextureBlendMode(childWindowStruct->sdlTexture, SDL_BLENDMODE_NONE);
    if (SDL_RenderCopy(parentRenderer, childWindowStruct->sdlTexture, NULL,
                       &destRect) != 0) {
        return False;
    }

    presentDrawableRectIfVisible(parent, &destRect);
    renderStatsTextureRelease(childWindowStruct->sdlTextureBytes);
    childWindowStruct->sdlTextureBytes = 0;
    SDL_DestroyTexture(childWindowStruct->sdlTexture);
    childWindowStruct->sdlTexture = NULL;
    childWindowStruct->contentsMergedToParent = True;
    if (childWindowStruct->sdlRenderer) {
        destroyWindowRenderer(childWindowStruct->sdlRenderer);
        childWindowStruct->sdlRenderer = NULL;
    }
    return True;
}

void mapRequestedChildren(Display *display, Window window)
{
    Window *children = GET_CHILDREN(window);
    size_t i;
    for (i = 0; i < GET_WINDOW_STRUCT(window)->children.length; i++) {
        if (children[i] == None)
            continue;

        if (GET_WINDOW_STRUCT(children[i])->mapState == Mapped) {
            WindowStruct *childStruct = GET_WINDOW_STRUCT(children[i]);
            if (childStruct->sdlTexture) {
                if (!mergeWindowDrawables(window, children[i])) {
                    LOG("Failed to merge mapped child drawables in %s\n",
                        __func__);
                    continue;
                }
            }
            childStruct->contentsMergedToParent = False;
            if (!childStruct->inputOnly) {
                XClearArea(display, children[i], 0, 0, 0, 0, False);
                SDL_Rect exposeRect = {0, 0, childStruct->w, childStruct->h};
                postExposeEvent(display, children[i], &exposeRect, 1);
            }
            mapRequestedChildren(display, children[i]);
        } else if (GET_WINDOW_STRUCT(children[i])->mapState == MapRequested) {
            if (!mergeWindowDrawables(window, children[i])) {
                LOG("Failed to merge the window drawables in %s\n", __func__);
                return;
            }
            WindowStruct *childStruct = GET_WINDOW_STRUCT(children[i]);
            childStruct->mapState = Mapped;
            if (!childStruct->inputOnly && !childStruct->contentsMergedToParent)
                XClearArea(display, children[i], 0, 0, 0, 0, False);
            childStruct->contentsMergedToParent = False;
            postEvent(display, children[i], MapNotify);
            postEvent(display, children[i], VisibilityNotify);
            if (!childStruct->inputOnly) {
                SDL_Rect exposeRect = {0, 0, childStruct->w, childStruct->h};
                postExposeEvent(display, children[i], &exposeRect, 1);
            }
            mapRequestedChildren(display, children[i]);
        }
    }
}

Bool configureWindow(Display *display,
                     Window window,
                     unsigned long value_mask,
                     XWindowChanges *values)
{
    /* Touches SDL (SDL_SetWindowPosition/Size) and pumps. Reached only via
     * configureWindowRouted and internal main-thread event handling, so assert
     * the main-thread invariant at the SDL source.
     */
    requireMainEventThread("configureWindow");

    /* Validate here, on the main thread, rather than in the XConfigureWindow /
     * XMoveWindow / XResizeWindow entry points: those run on the calling
     * worker, where reading the window's WindowStruct would race a concurrent
     * main-thread destroy. Running it on main serializes it with tree mutation.
     * Side effect (deliberate): on a bad window the client X error handler that
     * TYPE_CHECK's handleError dispatches now runs on the main thread rather
     * than the calling worker. Client handlers are thread-agnostic in practice.
     */
    TYPE_CHECK(window, WINDOW, display, False);
    if (window == SCREEN_WINDOW)
        return True;

    /* A move, resize, or restack relocates this window's cells in the shared
     * top-level backing, so any text stamps recorded for them are now stale.
     */
    flushTextStampsForWindow(window);
    Bool hasChanged = False;
    WindowStruct *windowStruct = GET_WINDOW_STRUCT(window);

    /* There is no external window-manager client in the SDL-backed
     * compatibility model. Honor the configure directly even if a toolkit
     * selected SubstructureRedirectMask internally.
     */
    Bool isMappedTopLevelWindow = IS_MAPPED_TOP_LEVEL_WINDOW(window);
    int oldX, oldY, oldWidth, oldHeight;
    GET_WINDOW_POS(window, oldX, oldY);
    GET_WINDOW_DIMS(window, oldWidth, oldHeight);
    MovedWindowSnapshot moveSnapshot = {0};
    Bool resizedWindow = False;
    Bool popupNeedsReposition = False;
    int resizedWidth = oldWidth, resizedHeight = oldHeight;
    if (!restackWindow(display, window, value_mask, values))
        return False;
    if (HAS_VALUE(value_mask, CWStackMode))
        hasChanged = True;
    if (HAS_VALUE(value_mask, CWBorderWidth) &&
        windowStruct->borderWidth != (unsigned int) values->border_width) {
        windowStruct->borderWidth = values->border_width;
        hasChanged = True;
    }
    if (HAS_VALUE(value_mask, CWX) || HAS_VALUE(value_mask, CWY)) {
        int x = oldX, y = oldY;
        if (HAS_VALUE(value_mask, CWX))
            x = values->x;
        if (HAS_VALUE(value_mask, CWY))
            y = values->y;
        if (isMappedTopLevelWindow && windowStruct->popupParent != None) {
            /* A parent-anchored popup is positioned relative to its parent
             * surface, not in absolute host coordinates. Record the new anchor
             * and defer the actual reposition to the single call after the size
             * block below, so a combined move+resize re-runs the positioner
             * once at the final size instead of first at the stale size.
             */
            windowStruct->x = x;
            windowStruct->y = y;
            windowStruct->popupAnchorX = x;
            windowStruct->popupAnchorY = y;
            if (x != oldX || y != oldY)
                popupNeedsReposition = True;
        } else if (isMappedTopLevelWindow && windowStruct->borrowedSdlWindow) {
            /* A borrowed overlay composites at an offset into the shared canvas
             * and owns no SDL window to move; record the origin for the
             * compositor and skip the SDL geometry calls, which would move the
             * shared host window instead.
             */
            windowStruct->x = x;
            windowStruct->y = y;
#ifdef __EMSCRIPTEN__
            if (x != oldX || y != oldY) {
                windowStruct->needsPresent = True;
                invalidateWasmCanvasComposite();
            }
#endif
        } else if (isMappedTopLevelWindow) {
            int hostX = x, hostY = y;
            topLevelWindowHostPosition(window, x, y, &hostX, &hostY);

            /* SDL_SetWindowPosition makes SDL echo a MOVED for this window.
             * This move is client-initiated and already gets its
             * ConfigureNotify from the postEvent below, so record the exact
             * host origin as an echo token (mirroring the resize path's
             * snapEcho) and the filter drops the matching MOVED, or a bare move
             * would deliver two ConfigureNotifies since the filter now lets a
             * mapped top-level MOVED through to clear the drag trail. Only arm
             * on a real position change: an unmoved window emits no echo, and a
             * stale token could otherwise match an unrelated later MOVED. No
             * pump is needed: the token matches whenever the echo arrives,
             * synchronous or not, so it avoids the re-entrant mid-configure
             * event processing the old pump forced. A reparenting WM (FVWM on
             * Xvnc) reports a frame-adjusted origin that will not match, so
             * such a client XMoveWindow still sees one benign extra
             * ConfigureNotify.
             */
            if (x != oldX || y != oldY) {
                windowStruct->moveEchoHostX = hostX;
                windowStruct->moveEchoHostY = hostY;

                /* Publish the coordinates before the valid flag: SDL_AtomicSet
                 * carries a full barrier, so the filter that reads the flag
                 * with SDL_AtomicGet sees the matching origin, never a torn
                 * one.
                 */
                SDL_AtomicSet(&windowStruct->moveEchoValid, 1);
            }
            SDL_SetWindowPosition(windowStruct->sdlWindow, hostX, hostY);
            if (windowStruct->overrideRedirect) {
                windowStruct->x = x;
                windowStruct->y = y;
            } else {
                SDL_GetWindowPosition(windowStruct->sdlWindow, &windowStruct->x,
                                      &windowStruct->y);
            }
        } else {
            if (windowStruct->mapState != UnMapped &&
                (oldX != x || oldY != y)) {
                moveSnapshot = snapshotMovedWindow(window, oldX, oldY, oldWidth,
                                                   oldHeight);
            }
            windowStruct->x = x;
            windowStruct->y = y;
        }
        if (oldX != windowStruct->x || oldY != windowStruct->y)
            hasChanged = True;
    }
    if (HAS_VALUE(value_mask, CWWidth) || HAS_VALUE(value_mask, CWHeight)) {
        int width = oldWidth, height = oldHeight;

        /* A zero or negative width/height is a protocol BadValue. Report it so
         * a client that installed its own error handler still learns of the bad
         * request. The default handler is non-fatal, and toolkits routinely
         * configure a not-yet-sized widget this way during setup, so
         * terminating here would be worse than ignoring the request. A resize
         * must be atomic though: reject the whole request before touching
         * either dimension, so a bad width can never leave a valid height half
         * applied.
         */
        if ((HAS_VALUE(value_mask, CWWidth) && values->width <= 0) ||
            (HAS_VALUE(value_mask, CWHeight) && values->height <= 0)) {
            handleError(0, display, window, 0, BadValue, 0);

            /* The move half of a combined request is already committed to
             * ws->x/y above (the non-popup branch also moved its SDL window
             * eagerly). Apply the deferred popup reposition here too before
             * bailing on the bad resize, so the popup surface does not diverge
             * from ws->x/y and leave pointer translation offset.
             */
            if (popupNeedsReposition)
                repositionAnchoredPopup(window);
            if (moveSnapshot.surface)
                SDL_FreeSurface(moveSnapshot.surface);

            /* Descendants clipped by ancestors' shapes cached their visible
             * regions at the old origin.
             */
            invalidateVisibleRegionForTopLevel(window);
            return False;
        }
        if (HAS_VALUE(value_mask, CWWidth))
            width = values->width;
        if (HAS_VALUE(value_mask, CWHeight))
            height = values->height;
#ifdef DEBUG_WINDOWS
        printWindowsHierarchy();
#endif
        LOG("configureWindow: window=%lu old=(%ux%u) new=(%ux%u) "
            "mappedTopLevel=%d\n",
            window, (unsigned) oldWidth, (unsigned) oldHeight, (unsigned) width,
            (unsigned) height, isMappedTopLevelWindow);
        if ((unsigned int) width != windowStruct->w ||
            (unsigned int) height != windowStruct->h) {
            if (isMappedTopLevelWindow && !windowStruct->borrowedSdlWindow) {
                /* SDL_SetWindowSize makes SDL post RESIZED/SIZE_CHANGED for
                 * this window. This resize is client-initiated and already gets
                 * its ConfigureNotify from the postEvent below, so arm the echo
                 * suppressor and pump synchronously to let the filter drop the
                 * echoed SDL events before disarming. Without this a client
                 * XResizeWindow would deliver two ConfigureNotifies.
                 * width/height are physical X11 pixels (top-levels are promoted
                 * to the backing size). SDL_SetWindowSize/GetWindowSize speak
                 * logical points, so convert through the top-level's effective
                 * HiDPI scale the same way snapTopLevelToResizeIncrements does;
                 * otherwise a 2x-Retina XResizeWindow would request a window
                 * twice the intended size and then record the logical size as
                 * physical. Self-scaling toolkits such as Motif/Tk keep logical
                 * geometry, so effectiveHiDpiScale returns 1.0 and the
                 * conversion is a no-op, as at scale 1.0 (Linux / CI dummy).
                 */
                double scaleX = effectiveHiDpiScaleX(windowStruct);
                double scaleY = effectiveHiDpiScaleY(windowStruct);
                int logicalWidth = (int) lround((double) width / scaleX);
                int logicalHeight = (int) lround((double) height / scaleY);
                SDL_AtomicSet(&windowStruct->suppressSdlResizeEcho, 1);
                SDL_SetWindowSize(windowStruct->sdlWindow, logicalWidth,
                                  logicalHeight);
#ifdef LIBX11_COMPAT_SDL3
                /* The SDL3 X11 driver can commit the requested size after
                 * SDL_SetWindowSize returns. Settle it while its events are
                 * still suppressed so gravity uses the accepted dimensions.
                 */
                const char *driver = SDL_GetCurrentVideoDriver();
                if (driver && strcmp(driver, "x11") == 0 &&
                    !SDL_SyncWindow(windowStruct->sdlWindow))
                    LOG("configureWindow: SDL_SyncWindow failed: %s\n",
                        SDL_GetError());
#endif
                SDL_PumpEvents();
                SDL_AtomicSet(&windowStruct->suppressSdlResizeEcho, 0);
                SDL_GetWindowSize(windowStruct->sdlWindow, &logicalWidth,
                                  &logicalHeight);
                width = (int) lround((double) logicalWidth * scaleX);
                height = (int) lround((double) logicalHeight * scaleY);
                LOG("configureWindow: SDL reports actual=(%ux%u)\n",
                    (unsigned) width, (unsigned) height);
            }
            windowStruct->w = (unsigned int) width;
            windowStruct->h = (unsigned int) height;
            if (windowStruct->sdlTexture)
                resizeWindowTexture(window);
#ifdef __EMSCRIPTEN__
            /* Only borrowed top-levels share the single canvas composite and so
             * need an explicit invalidate on resize. Windows that own their SDL
             * window get their present from
             * SDL_SetWindowSize/resizeWindowTexture above, and non-top-level
             * children never reach this branch.
             */
            if (isMappedTopLevelWindow && windowStruct->borrowedSdlWindow) {
                windowStruct->needsPresent = True;
                invalidateWasmCanvasComposite();
            }
#endif
            if (isMappedTopLevelWindow && windowStruct->popupParent != None)
                popupNeedsReposition = True;
            hasChanged = True;
            resizedWindow = True;
            resizedWidth = width;
            resizedHeight = height;
        }
    }

    /* Re-run an anchored popup's positioner exactly once, after both the move
     * and resize blocks have settled windowStruct->x/y and the SDL window size.
     * An xdg_popup's geometry is fixed by its positioner at creation, and
     * SDL_SetWindowSize only grows the surface buffer, so without this the
     * compositor keeps clipping a menu resized after mapping (Motif switching
     * the armed pulldown from a short menu to a taller one) to its creation
     * rectangle. Doing it here, rather than inside each block, repositions a
     * combined move+resize a single time at the final geometry instead of first
     * at the stale size. Only anchored popups need it (popupParent is set only
     * on the SDL3 popup path); absolute top-levels move and resize through the
     * SDL_SetWindowPosition/Size calls above alone.
     */
    if (popupNeedsReposition)
        repositionAnchoredPopup(window);

#ifdef __EMSCRIPTEN__
    if (isMappedTopLevelWindow && clampBorrowedOverlayToHost(window))
        hasChanged = True;
#endif

    if (!hasChanged)
        return True;

    /* Any move/resize/restack on this window invalidates the sibling-occlusion
     * clip for everything under the same top-level: lower siblings may newly
     * see, and previously occluded windows may now expose pixels under the
     * moved one. ensureVisibleRegion recomputes lazily on demand; this call
     * site only marks the cache stale.
     */
    invalidateVisibleRegionForTopLevel(window);
    if (!postEvent(display, window, ConfigureNotify)) {
        if (moveSnapshot.surface)
            SDL_FreeSurface(moveSnapshot.surface);
        return False;
    }
    if (resizedWindow)
        postResizeConfigureForMappedChildren(
            display, window, oldWidth, oldHeight, resizedWidth, resizedHeight);

    if (isMappedTopLevelWindow && windowStruct->sdlWindow) {
        replayTargetOfferWindow(SDL_GetWindowID(windowStruct->sdlWindow),
                                windowStruct->x, windowStruct->y,
                                (int) windowStruct->w, (int) windowStruct->h);
    }

    timelineTapConfigure(window, windowStruct->x, windowStruct->y,
                         windowStruct->w, windowStruct->h);
    if (windowStruct->mapState != UnMapped &&
        (oldX != windowStruct->x || oldY != windowStruct->y ||
         (unsigned int) oldWidth != windowStruct->w ||
         (unsigned int) oldHeight != windowStruct->h)) {
        if (oldX != windowStruct->x || oldY != windowStruct->y) {
            postParentExposureForOldArea(display, window, oldX, oldY, oldWidth,
                                         oldHeight, window);
            Bool sameSize = (unsigned int) oldWidth == windowStruct->w &&
                            (unsigned int) oldHeight == windowStruct->h;
            Bool restored =
                sameSize && restoreMovedWindowSnapshot(window, &moveSnapshot);
            if (!sameSize && moveSnapshot.surface)
                SDL_FreeSurface(moveSnapshot.surface);
            postMovedWindowExposure(display, window, !restored);
        } else {
            Bool postedFullWindowExpose =
                postResizeExpose(display, window, oldWidth, oldHeight);

            /* Skip this full-window Expose when postResizeExpose already
             * emitted one (the mapped top-level whole-window-clear path), so
             * the client does not receive two identical full-window exposes.
             */
            if (isMappedTopLevelWindow && !postedFullWindowExpose) {
                SDL_Rect fullWindow = {
                    0,
                    0,
                    (int) windowStruct->w,
                    (int) windowStruct->h,
                };
                postExposeEvent(display, window, &fullWindow, 1);
            }
            if ((unsigned int) oldWidth > windowStruct->w ||
                (unsigned int) oldHeight > windowStruct->h) {
                /* Shrink in place: the window keeps its top-left content, so it
                 * must stay clipped; only the vacated L-shape is cleared.
                 */
                postParentExposureForOldArea(display, window, oldX, oldY,
                                             oldWidth, oldHeight, None);
            }
        }
    }
    return True;
}
