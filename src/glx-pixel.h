#ifndef LIBX11_COMPAT_GLX_PIXEL_H
#define LIBX11_COMPAT_GLX_PIXEL_H

#include <stdint.h>

/* TrueColor channel masks consist of contiguous bits. */
static inline unsigned long glxPackChannel(unsigned char value,
                                           unsigned long mask)
{
    if (!mask)
        return 0;
    unsigned int shift = (unsigned int) __builtin_ctzl(mask);
    uint64_t max = mask >> shift;
    return (unsigned long) ((((uint64_t) value * max + 127) / 255) << shift) &
           mask;
}

static inline unsigned char glxUnpackChannel(unsigned long pixel,
                                             unsigned long mask)
{
    if (!mask)
        return 0;
    unsigned int shift = (unsigned int) __builtin_ctzl(mask);
    uint64_t max = mask >> shift;
    uint64_t value = (pixel & mask) >> shift;
    return (unsigned char) ((value * 255 + max / 2) / max);
}

#endif
