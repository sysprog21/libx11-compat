#include <stdio.h>
#include <stdlib.h>

#include <X11/Xlib.h>
#include <X11/extensions/XInput.h>
#include <X11/extensions/XInput2.h>

#define FAIL(...)                     \
    do {                              \
        fprintf(stderr, __VA_ARGS__); \
        fputc('\n', stderr);          \
        exit(1);                      \
    } while (0)

#define CHECK(cond, ...)       \
    do {                       \
        if (!(cond))           \
            FAIL(__VA_ARGS__); \
    } while (0)

/* libXi-compat reports "no extra input devices": the extension is absent, the
 * device list is empty, and the per-device calls are inert, which is what
 * toolkits probing for optional hardware (spaceballs, dial boxes) expect.
 */
int main(void)
{
    if (!getenv("SDL_VIDEODRIVER"))
        setenv("SDL_VIDEODRIVER", "dummy", 1);

    Display *display = XOpenDisplay(NULL);
    CHECK(display != NULL, "XOpenDisplay failed");

    XExtensionVersion *version = XGetExtensionVersion(display, INAME);
    CHECK(version != NULL, "XGetExtensionVersion returned NULL");
    CHECK(!version->present, "XInput must be reported absent");
    XFree(version);

    int count = -1;
    XDeviceInfo *devices = XListInputDevices(display, &count);
    CHECK(devices == NULL && count == 0,
          "XListInputDevices must report no devices (got %p, %d)",
          (void *) devices, count);
    XFreeDeviceList(devices); /* NULL-safe */

    CHECK(XOpenDevice(display, 1) == NULL, "XOpenDevice must fail");
    CHECK(XCloseDevice(display, NULL) == Success, "XCloseDevice");
    CHECK(XSelectExtensionEvent(display, DefaultRootWindow(display), NULL, 0) ==
              Success,
          "XSelectExtensionEvent must be a successful no-op");
    int valuator = 0;
    CHECK(XSetDeviceValuators(display, NULL, &valuator, 0, 1) == BadRequest,
          "XSetDeviceValuators must refuse");

    /* XI2 is reported unsupported so probing clients fall back to core events.
     */
    int xi2Major = 2, xi2Minor = 0;
    CHECK(XIQueryVersion(display, &xi2Major, &xi2Minor) == BadRequest,
          "XIQueryVersion must report XI2 unsupported");
    int xi2Count = -1;
    CHECK(XIQueryDevice(display, XIAllDevices, &xi2Count) == NULL &&
              xi2Count == 0,
          "XIQueryDevice must report no devices");
    XIFreeDeviceInfo(NULL);

    XCloseDisplay(display);
    puts("test_xi_link: ok");
    return 0;
}
