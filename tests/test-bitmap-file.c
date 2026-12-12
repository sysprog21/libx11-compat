#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(void)
{
    char path[] = "/tmp/x11compat-bitmap-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0)
        return 1;
    FILE *file = fdopen(fd, "w");
    if (!file) {
        close(fd);
        unlink(path);
        return 1;
    }
    fputs(
        "#define image_width 16\n#define image_height 2\n"
        "static unsigned char image_bits[] = { 0x01, 0x02, 0x03 };\n",
        file);
    if (fclose(file) != 0) {
        unlink(path);
        return 1;
    }
    Display *display = XOpenDisplay(NULL);
    if (!display) {
        unlink(path);
        return 1;
    }
    unsigned int width = 91, height = 92;
    unsigned char *data = NULL;
    Pixmap bitmap = None;
    int a = XReadBitmapFileData(path, &width, &height, &data, NULL, NULL);
    int b = XReadBitmapFile(display, DefaultRootWindow(display), path, &width,
                            &height, &bitmap, NULL, NULL);
    if (a != BitmapFileInvalid || b != BitmapFileInvalid || width != 91 ||
        height != 92 || data != NULL || bitmap != None) {
        fprintf(stderr, "truncated bitmap returned %d and %d\n", a, b);
        XCloseDisplay(display);
        unlink(path);
        return 1;
    }
    file = fopen(path, "w");
    if (!file) {
        XCloseDisplay(display);
        unlink(path);
        return 1;
    }
    fputs(
        "#define image_width 16\n#define image_height 2\n"
        "static unsigned char image_bits[] = { 0x01, 0x02, 0x03, 0x04 };\n",
        file);
    if (fclose(file) != 0) {
        XCloseDisplay(display);
        unlink(path);
        return 1;
    }
    int xhot = 0, yhot = 0;
    a = XReadBitmapFileData(path, &width, &height, &data, &xhot, &yhot);
    const unsigned char expected[] = {1, 2, 3, 4};
    int valid = a == BitmapSuccess && width == 16 && height == 2 && data &&
                memcmp(data, expected, sizeof(expected)) == 0 && xhot == -1 &&
                yhot == -1;
    b = XReadBitmapFile(display, DefaultRootWindow(display), path, &width,
                        &height, &bitmap, &xhot, &yhot);
    valid = valid && b == BitmapSuccess && bitmap != None && width == 16 &&
            height == 2 && xhot == -1 && yhot == -1;
    if (data)
        XFree(data);
    if (bitmap != None)
        XFreePixmap(display, bitmap);
    XCloseDisplay(display);
    unlink(path);
    if (!valid) {
        fprintf(stderr, "complete bitmap returned %d and %d\n", a, b);
        return 1;
    }
    puts("test-bitmap-file: ok");
    return 0;
}
