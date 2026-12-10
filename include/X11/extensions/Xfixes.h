#ifndef _XFIXES_H_
#define _XFIXES_H_

#include <X11/Xlib.h>

/* XInput2.h takes this type from Xfixes.h. */
typedef XID PointerBarrier;

extern Bool XFixesQueryExtension(Display *dpy,
                                 int *event_base_return,
                                 int *error_base_return);

#endif /* _XFIXES_H_ */
