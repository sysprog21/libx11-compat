/* Print a hash of a drawable's side x side pixels and end the line. */
#ifndef PROBE_HASH_H
#define PROBE_HASH_H

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdint.h>
#include <stdio.h>

static int printPixels(Display *d, Drawable from, int side)
{
    XImage *im = XGetImage(d, from, 0, 0, (unsigned) side, (unsigned) side,
                           AllPlanes, ZPixmap);
    if (!im)
        return 0;
    uint64_t hash = 1469598103934665603ULL;
    for (int y = 0; y < side; y++)
        for (int x = 0; x < side; x++) {
            hash ^= XGetPixel(im, x, y) & 0xffffff;
            hash *= 1099511628211ULL;
        }
    XDestroyImage(im);
    printf("%016llx\n", (unsigned long long) hash);
    return 1;
}

#endif
