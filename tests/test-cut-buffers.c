/* Run against the shim or system libX11 on a fresh Xvfb. */
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <stdio.h>
#include <string.h>

#define CHECK(condition)                                            \
    do {                                                            \
        if (!(condition)) {                                         \
            fprintf(stderr, "line %d: %s\n", __LINE__, #condition); \
            return 1;                                               \
        }                                                           \
    } while (0)

static int errorCode;

static int recordError(Display *display, XErrorEvent *event)
{
    (void) display;
    errorCode = event->error_code;
    return 0;
}

static int matches(char *data, int count, const void *expected, int length)
{
    int result = data && count == length &&
                 memcmp(data, expected, length) == 0 && data[length] == '\0';
    XFree(data);
    return result;
}

int main(void)
{
    Display *display = XOpenDisplay(NULL);
    CHECK(display);
    XErrorHandler previousHandler = XSetErrorHandler(recordError);
    Window root = RootWindow(display, 0);
    int count = -1;
    CHECK(XFetchBytes(display, &count) == NULL && count == 0);
    CHECK(XStoreBuffer(display, "x", 1, -1) == 0);
    count = -1;
    CHECK(XFetchBuffer(display, &count, 8) == NULL && count == 0);

    const char payload[] = {'a', '\0', 'b'};
    CHECK(XStoreBytes(display, "longer", 6));
    CHECK(XStoreBytes(display, payload, sizeof(payload)));
    char *data = XFetchBytes(display, &count);
    CHECK(matches(data, count, payload, sizeof(payload)));
    XSync(display, False);
    CHECK(errorCode == 0);

    XRotateBuffers(display, 1);
    XSync(display, False);
    CHECK(errorCode == BadMatch);
    errorCode = 0;
    data = XFetchBytes(display, &count);
    CHECK(matches(data, count, payload, sizeof(payload)));

    Atom type;
    int format;
    unsigned long items, remaining;
    unsigned char *property;
    CHECK(XGetWindowProperty(display, root, XA_CUT_BUFFER0, 0, 1, False,
                             XA_STRING, &type, &format, &items, &remaining,
                             &property) == Success);
    CHECK(type == XA_STRING && format == 8 && !remaining);
    CHECK(matches((char *) property, items, payload, sizeof(payload)));

    CHECK(XStoreBuffer(display, "", 0, 7));
    data = XFetchBuffer(display, &count, 7);
    CHECK(matches(data, count, "", 0));

    const short shortValue = 0x1234;
    XChangeProperty(display, root, XA_CUT_BUFFER7, XA_STRING, 16,
                    PropModeReplace, (const unsigned char *) &shortValue, 1);
    data = XFetchBuffer(display, &count, 7);
    CHECK(count == 1 && data);
    CHECK(memcmp(data, &shortValue, sizeof(shortValue)) == 0);
    CHECK(data[sizeof(shortValue)] == '\0');
    XFree(data);
    const long longValue = 1;
    XChangeProperty(display, root, XA_CUT_BUFFER7, XA_STRING, 32,
                    PropModeReplace, (const unsigned char *) &longValue, 1);
    CHECK(XFetchBuffer(display, &count, 7) == NULL && count == 0);
    XChangeProperty(display, root, XA_CUT_BUFFER7, XA_CARDINAL, 32,
                    PropModeReplace, (const unsigned char *) &longValue, 1);
    CHECK(XFetchBuffer(display, &count, 7) == NULL && count == 0);

    for (int i = 0; i < 8; ++i) {
        char value = '0' + i;
        CHECK(XStoreBuffer(display, &value, 1, i));
    }
    const int shifts[] = {1, -1, 8, -10};
    int position = 0;
    for (size_t j = 0; j < sizeof(shifts) / sizeof(shifts[0]); ++j) {
        CHECK(XRotateBuffers(display, shifts[j]));
        position = (position + shifts[j] % 8 + 8) % 8;
        for (int i = 0; i < 8; ++i) {
            char expected = '0' + (i - position + 8) % 8;
            data = XFetchBuffer(display, &count, i);
            CHECK(matches(data, count, &expected, 1));
        }
    }

    XSync(display, False);
    CHECK(errorCode == 0);
    XSetErrorHandler(previousHandler);
    XCloseDisplay(display);
    puts("test-cut-buffers: ok");
    return 0;
}
