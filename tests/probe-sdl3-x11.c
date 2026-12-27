/*
 * Which native X extensions SDL3's x11 driver finds with this library linked
 * in. It asks the host libraries that SDL loaded, on SDL's own Display.
 */
#include <SDL3/SDL.h>
#include <X11/Xlib.h>
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

typedef int (*QueryFn)(Display *, int *, int *);

static QueryFn hostQuery(const char *library, const char *name)
{
    void *handle = dlopen(library, RTLD_LAZY | RTLD_NOLOAD);
    QueryFn query = NULL;
    if (handle)
        *(void **) &query = dlsym(handle, name);
    return query;
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "--hint-override") == 0 &&
        !SDL_SetHintWithPriority(SDL_HINT_VIDEO_DRIVER, "x11",
                                 SDL_HINT_OVERRIDE)) {
        fprintf(stderr, "could not override SDL video driver hint: %s\n",
                SDL_GetError());
        return 1;
    }
    if (!XOpenDisplay(NULL)) {
        fprintf(stderr, "XOpenDisplay failed\n");
        return 1;
    }
    const char *driver = SDL_GetCurrentVideoDriver();
    if (!driver || strcmp(driver, "x11")) {
        fprintf(stderr, "SDL3 runs its %s driver, not x11\n",
                driver ? driver : "(null)");
        return 1;
    }
    SDL_Window *window = SDL_CreateWindow("probe", 64, 48, 0);
    Display *host = window ? SDL_GetPointerProperty(
                                 SDL_GetWindowProperties(window),
                                 SDL_PROP_WINDOW_X11_DISPLAY_POINTER, NULL)
                           : NULL;
    if (!host) {
        fprintf(stderr, "no SDL3 X11 window: %s\n", SDL_GetError());
        return 1;
    }

    static const struct {
        const char *extension, *library, *query;
        /* Xlib's own Status, or Success (zero) from XIQueryVersion. */
        int found;
    } probes[] = {
        {"RANDR", "libXrandr.so.2", "XRRQueryExtension", True},
        {"SYNC", "libXext.so.6", "XSyncQueryExtension", True},
        {"XInput2", "libXi.so.6", "XIQueryVersion", Success},
    };
    int missing = 0;
    for (size_t i = 0; i < sizeof(probes) / sizeof(probes[0]); i++) {
        QueryFn query = hostQuery(probes[i].library, probes[i].query);

        /* The version SDL announced: XInput2 rejects a lower one afterwards.
         * The other two only write here.
         */
        int first = 2, second = 4;
        int found = query && query(host, &first, &second) == probes[i].found;
        printf("%s %s\n", probes[i].extension, found ? "found" : "missing");
        missing += !found;
    }
    SDL_DestroyWindow(window);
    return missing != 0;
}
