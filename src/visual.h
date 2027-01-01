#ifndef VISUAL_H
#define VISUAL_H

#include <X11/Xlib.h>
#include <X11/Xutil.h>

Bool initVisuals();
void freeVisuals();
Visual *getDefaultVisual(int screenIndex);

#endif  // VISUAL_H
