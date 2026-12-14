#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    const char *type;
    unsigned int width;
    const char *values;
    const unsigned char *expected;
    bool hotspot;
} BitmapCase;

static bool checkPixels(Display *display, Pixmap bitmap, const BitmapCase *test)
{
    XImage *image =
        XGetImage(display, bitmap, 0, 0, test->width, 2, 1, ZPixmap);
    if (!image)
        return false;
    bool valid = true;
    size_t bytesPerRow = (test->width + 7) / 8;
    for (unsigned int y = 0; y < 2; y++) {
        for (unsigned int x = 0; x < test->width; x++) {
            unsigned char byte = test->expected[y * bytesPerRow + x / 8];
            if (XGetPixel(image, x, y) != ((byte >> (x % 8)) & 1u))
                valid = false;
        }
    }
    XDestroyImage(image);
    return valid;
}

static bool checkBitmap(Display *display, const BitmapCase *test)
{
    char path[] = "/tmp/x11compat-bitmap-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0)
        return false;
    FILE *file = fdopen(fd, "w");
    if (!file) {
        close(fd);
        unlink(path);
        return false;
    }
    int written = fprintf(
        file, "#define image_width %u\n#define image_height 2\n", test->width);
    if (written >= 0 && test->hotspot)
        written = fputs("#define image_x_hot 2\n#define image_y_hot 1\n", file);
    if (written >= 0)
        written = fprintf(file, "static %s image_bits[] = {\n%s };\n",
                          test->type, test->values);
    if (fclose(file) != 0 || written < 0) {
        unlink(path);
        return false;
    }

    unsigned int width = 91, height = 92;
    int xhot = 93, yhot = 94;
    unsigned char *data = NULL;
    int dataStatus =
        XReadBitmapFileData(path, &width, &height, &data, &xhot, &yhot);
    bool dataValid;
    int expectedX = test->hotspot ? 2 : -1;
    int expectedY = test->hotspot ? 1 : -1;
    if (test->expected) {
        size_t size = 2 * ((test->width + 7) / 8);
        dataValid = dataStatus == BitmapSuccess && width == test->width &&
                    height == 2 && xhot == expectedX && yhot == expectedY &&
                    data && memcmp(data, test->expected, size) == 0;
    } else {
        dataValid = dataStatus == BitmapFileInvalid && width == 91 &&
                    height == 92 && xhot == 93 && yhot == 94 && !data;
    }
    if (data)
        XFree(data);

    width = 91;
    height = 92;
    xhot = 93;
    yhot = 94;
    Pixmap bitmap = None;
    int pixmapStatus =
        XReadBitmapFile(display, DefaultRootWindow(display), path, &width,
                        &height, &bitmap, &xhot, &yhot);
    bool pixmapValid;
    if (test->expected) {
        pixmapValid = pixmapStatus == BitmapSuccess && width == test->width &&
                      height == 2 && xhot == expectedX && yhot == expectedY &&
                      bitmap != None && checkPixels(display, bitmap, test);
    } else {
        pixmapValid = pixmapStatus == BitmapFileInvalid && width == 91 &&
                      height == 92 && xhot == 93 && yhot == 94 &&
                      bitmap == None;
    }
    if (bitmap != None)
        XFreePixmap(display, bitmap);
    unlink(path);

    if (!dataValid || !pixmapValid)
        fprintf(stderr,
                "%s width %u (%s): data status %d, pixmap status %d"
                " (data %s, pixmap %s)\n",
                test->type, test->width, test->values, dataStatus, pixmapStatus,
                dataValid ? "ok" : "failed", pixmapValid ? "ok" : "failed");
    return dataValid && pixmapValid;
}

int main(void)
{
    const BitmapCase cases[] = {
        {"unsigned char", 16, "0x01, 0x02, 0x03", NULL, false},
        {"unsigned char", 16, "0x01, 0x02, 0x03, 0x04",
         (const unsigned char[]) {1, 2, 3, 4}, false},
        {"short", 8, "0xa53c, 0xF069", (const unsigned char[]) {0x3c, 0x69},
         true},
        {"short", 9, "0x013c, 0x0069",
         (const unsigned char[]) {0x3c, 0x01, 0x69, 0x00}, false},
        {"short", 16, "0xabcd, 0xA",
         (const unsigned char[]) {0xcd, 0xab, 0x0a, 0x00}, false},
        {"short", 17, "0x1234,0xa501,\n 0x5678, 0xbc00",
         (const unsigned char[]) {0x34, 0x12, 0x01, 0x78, 0x56, 0x00}, false},
        {"short", 25, "0x1234, 0x0133, 0x5678, 0x0022",
         (const unsigned char[]) {0x34, 0x12, 0x33, 0x01, 0x78, 0x56, 0x22,
                                  0x00},
         false},
        {"short", 17, "0x1234, 0xa501, 0x5678", NULL, true},
    };

    Display *display = XOpenDisplay(NULL);
    if (!display) {
        fputs("test-bitmap-file: XOpenDisplay failed\n", stderr);
        return 1;
    }
    bool valid = true;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        if (!checkBitmap(display, &cases[i]))
            valid = false;
    }
    XCloseDisplay(display);
    if (!valid)
        return 1;
    puts("test-bitmap-file: ok");
    return 0;
}
