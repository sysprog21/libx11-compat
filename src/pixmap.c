#include "X11/Xlib.h"
#include <limits.h>
#include <stdint.h>
#include <string.h>
#include "drawing.h"
#include "errors.h"
#include "resource-types.h"
#include "display.h"
#include "colors.h"

Pixmap XCreatePixmapFromBitmapData(Display *display,
                                   Drawable d,
                                   char *data,
                                   unsigned int width,
                                   unsigned int height,
                                   unsigned long fg,
                                   unsigned long bg,
                                   unsigned int depth);

static Bool isSupportedPixmapDepth(unsigned int depth)
{
    return depth == 1 || depth == 16 || depth == 24 || depth == 32;
}

static Bool bitmapBitIsSet(const char *data,
                           unsigned int x,
                           unsigned int y,
                           unsigned int width)
{
    /* Caller validates width > 0 and width <= UINT_MAX - 7 before calling. */
    unsigned int bytesPerRow = (width + 7) / 8;
    unsigned char byte = (unsigned char) data[(size_t) y * bytesPerRow + x / 8];
    return (byte & (1u << (x % 8))) != 0;
}

static Pixmap createPixmapFromPixels(Display *display,
                                     unsigned int width,
                                     unsigned int height,
                                     const Uint32 *pixels,
                                     unsigned int depth)
{
    Pixmap pixmap = XCreatePixmap(display, SCREEN_WINDOW, width, height, depth);
    if (pixmap == None)
        return None;
    SDL_Texture *texture = GET_PIXMAP_TEXTURE(pixmap);

    /* SDL_UpdateTexture takes pitch as int; reject widths whose RGBA8888 row
     * size would not fit, before the implicit cast truncates it.
     */
    if (width > (unsigned int) INT_MAX / sizeof(Uint32)) {
        XFreePixmap(display, pixmap);
        return None;
    }
#ifdef LIBX11_COMPAT_SDL3
    /* SDL3's software renderer does not reliably reflect an SDL_UpdateTexture
     * into a render-target texture's readable surface once the renderer has
     * been used for other targets. Populate the target the canonical way:
     * upload to a staging texture and render it onto the pixmap target with
     * blending disabled so the source pixels overwrite verbatim.
     */
    SDL_Renderer *renderer = GET_WINDOW_STRUCT(SCREEN_WINDOW)->sdlRenderer;
    SDL_Texture *staging =
        SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA8888,
                          SDL_TEXTUREACCESS_STATIC, (int) width, (int) height);
    if (!staging) {
        LOG("SDL_CreateTexture (staging) failed in %s: %s\n", __func__,
            SDL_GetError());
        XFreePixmap(display, pixmap);
        return None;
    }
    SDL_SetTextureBlendMode(staging, SDL_BLENDMODE_NONE);
    if (SDL_UpdateTexture(staging, NULL, pixels,
                          (int) (width * sizeof(Uint32))) != 0) {
        LOG("SDL_UpdateTexture failed in %s: %s\n", __func__, SDL_GetError());
        SDL_DestroyTexture(staging);
        XFreePixmap(display, pixmap);
        return None;
    }
    SDL_Texture *prevTarget = SDL_GetRenderTarget(renderer);
    int copyResult = SDL_SetRenderTarget(renderer, texture);
    if (copyResult == 0)
        copyResult = SDL_RenderCopy(renderer, staging, NULL, NULL);
    SDL_SetRenderTarget(renderer, prevTarget);
    SDL_DestroyTexture(staging);
    if (copyResult != 0) {
        LOG("staging blit failed in %s: %s\n", __func__, SDL_GetError());
        XFreePixmap(display, pixmap);
        return None;
    }
#else
    if (SDL_UpdateTexture(texture, NULL, pixels,
                          (int) (width * sizeof(Uint32))) != 0) {
        LOG("SDL_UpdateTexture failed in %s: %s\n", __func__, SDL_GetError());
        XFreePixmap(display, pixmap);
        return None;
    }
#endif
    return pixmap;
}

Pixmap libx11CompatCreatePixmapWithId(Display *display,
                                      Pixmap pixmap,
                                      Drawable drawable,
                                      unsigned int width,
                                      unsigned int height,
                                      unsigned int depth)
{
    (void) drawable;
    if (width == 0 || height == 0) {
        LOG("Width and/or height are 0 in XCreatePixmap: w = %u, h = %u\n",
            width, height);
        handleError(0, display, None, 0, BadValue, 0);
        FREE_XID(pixmap);
        return None;
    }
    if (!isSupportedPixmapDepth(depth)) {
        LOG("Got unsupported depth (%u) in XCreatePixmap\n", depth);
        handleError(0, display, None, 0, BadValue, 0);
        FREE_XID(pixmap);
        return None;
    }
    PixmapStruct *pixmapStruct = malloc(sizeof(PixmapStruct));
    if (!pixmapStruct) {
        FREE_XID(pixmap);
        handleOutOfMemory(0, display, 0, 0);
        return None;
    }
    SDL_Texture *texture = SDL_CreateTexture(
        GET_WINDOW_STRUCT(SCREEN_WINDOW)->sdlRenderer, SDL_PIXELFORMAT_RGBA8888,
        SDL_TEXTUREACCESS_TARGET, (int) width, (int) height);
    if (!texture) {
        fprintf(stderr, "SDL_CreateTexture failed in XCreatePixmap: %s\n",
                SDL_GetError());
        free(pixmapStruct);
        FREE_XID(pixmap);
        handleOutOfMemory(0, display, 0, 0);
        return None;
    }
    pixmapStruct->texture = texture;
    pixmapStruct->width = width;
    pixmapStruct->height = height;
    pixmapStruct->depth = depth;
    atomic_init(&pixmapStruct->refs, 1);
    pixmapStruct->readback = NULL;
    pixmapStruct->readbackDirty = True;
    atomic_init(&pixmapStruct->writeSerial, 0);
    pixmapStruct->stippleStamp = NULL;
    pixmapStruct->stampRenderer = NULL;
    pixmapStruct->stampFg = 0;
    pixmapStruct->stampBg = 0;
    pixmapStruct->stampOpaque = False;
    SET_XID_TYPE(pixmap, PIXMAP);
    SET_XID_VALUE(pixmap, pixmapStruct);

    SDL_Renderer *renderer;
    GET_RENDERER(pixmap, renderer);
    applySdlDrawState(renderer, NULL, SDL_BLENDMODE_NONE, 0);
    SDL_RenderClear(renderer);
    return pixmap;
}

Pixmap XCreatePixmap(Display *display,
                     Drawable drawable,
                     unsigned int width,
                     unsigned int height,
                     unsigned int depth)
{
    // https://tronche.com/gui/x/xlib/pixmap-and-cursor/XCreatePixmap.html
    SET_X_SERVER_REQUEST(display, X_CreatePixmap);
    XID pixmap = ALLOC_XID();
    if (pixmap == None) {
        LOG("Out of memory: Could not allocate XID in XCreatePixmap!\n");
        handleOutOfMemory(0, display, 0, 0);
        return None;
    }
    return libx11CompatCreatePixmapWithId(display, pixmap, drawable, width,
                                          height, depth);
}

void retainPixmap(PixmapStruct *pixmap)
{
    if (pixmap)
        atomic_fetch_add_explicit(&pixmap->refs, 1, memory_order_relaxed);
}

void releasePixmap(PixmapStruct *pixmap)
{
    if (!pixmap ||
        atomic_fetch_sub_explicit(&pixmap->refs, 1, memory_order_acq_rel) != 1)
        return;
    freePixmapReadback(pixmap);
    freePixmapStippleStamp(pixmap);
    SDL_DestroyTexture(pixmap->texture);
    free(pixmap);
}

int XFreePixmap(Display *display, Pixmap pixmap)
{
    // https://tronche.com/gui/x/xlib/pixmap-and-cursor/XFreePixmap.html
    SET_X_SERVER_REQUEST(display, X_FreePixmap);
    TYPE_CHECK(pixmap, PIXMAP, display, 0);
    PixmapStruct *pixmapStruct = GET_PIXMAP_STRUCT(pixmap);
    SET_XID_VALUE(pixmap, NULL);
    SET_XID_TYPE(pixmap, CLOSED_PIXMAP);
    /* Stipple stamps are reached through live XIDs during renderer teardown. */
    freePixmapStippleStamp(pixmapStruct);
    releasePixmap(pixmapStruct);
    return 1;
}

Pixmap XCreateBitmapFromData(Display *display,
                             Drawable d,
                             _Xconst char *data,
                             unsigned int width,
                             unsigned int height)
{
    return XCreatePixmapFromBitmapData(display, d, (char *) data, width, height,
                                       0xFFFFFFFF, 0xFF000000, 1);
}

Pixmap XCreatePixmapFromBitmapData(Display *display,
                                   Drawable d,
                                   char *data,
                                   unsigned int width,
                                   unsigned int height,
                                   unsigned long fg,
                                   unsigned long bg,
                                   unsigned int depth)
{
    SET_X_SERVER_REQUEST(display, X_CreatePixmap);
    TYPE_CHECK(d, DRAWABLE, display, None);
    if (width == 0 || height == 0 || !data) {
        handleError(0, display, None, 0, BadValue, 0);
        return None;
    }
    if (!isSupportedPixmapDepth(depth)) {
        handleError(0, display, None, 0, BadValue, 0);
        return None;
    }

    /* Guard against width*height overflow before alloc, and against (width + 7)
     * wrapping inside bitmapBitIsSet. Both feed into pointer arithmetic that
     * would otherwise walk off the heap.
     */
    if (width > UINT_MAX - 7 ||
        width > SIZE_MAX / sizeof(Uint32) / (size_t) height) {
        handleError(0, display, None, 0, BadValue, 0);
        return None;
    }
    XcPixelFormat format = xcAllocFormat(SDL_PIXELFORMAT_RGBA8888);
    if (!format) {
        handleOutOfMemory(0, display, 0, 0);
        return None;
    }
    Uint32 foreground = mapColorToPixel(format, fg);
    Uint32 background = mapColorToPixel(format, bg);
    Uint32 *pixels = malloc(sizeof(Uint32) * (size_t) width * (size_t) height);
    if (!pixels) {
        xcFreeFormat(format);
        handleOutOfMemory(0, display, 0, 0);
        return None;
    }
    for (unsigned int y = 0; y < height; y++) {
        for (unsigned int x = 0; x < width; x++) {
            pixels[(size_t) y * width + x] =
                bitmapBitIsSet(data, x, y, width) ? foreground : background;
        }
    }

    Pixmap pixmap =
        createPixmapFromPixels(display, width, height, pixels, depth);
    free(pixels);
    xcFreeFormat(format);
    return pixmap;
}

XPixmapFormatValues *XListPixmapFormats(Display *dpy, int *count)
{
    (void) dpy;
    static const XPixmapFormatValues formats[] = {
        {.depth = 32, .bits_per_pixel = 32, .scanline_pad = 32},
        {.depth = 24, .bits_per_pixel = 32, .scanline_pad = 32},
        {.depth = 16, .bits_per_pixel = 16, .scanline_pad = 16},
        {.depth = 1, .bits_per_pixel = 1, .scanline_pad = 8},
    };
    XPixmapFormatValues *copy = malloc(sizeof(formats));
    if (!copy)
        return NULL;
    memcpy(copy, formats, sizeof(formats));
    if (count) {
        *count = (int) (sizeof(formats) / sizeof(formats[0]));
    }
    return copy;
}
