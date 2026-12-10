/*
 * Minimal libXi (X Input Extension 1.x) surface, plus XI2 entry points that
 * report "not supported" so consumers that probe XIQueryVersion (GTK, Qt,
 * configure checks) link and fall back to core events instead of failing.
 *
 * The 1.x side: There is no X server and no
 * extra input devices behind libx11-compat: the core pointer and keyboard are
 * delivered as ordinary core events, so device enumeration reports an empty
 * list, XOpenDevice yields NULL, and the remaining per-device calls are
 * inert. That is what toolkits probing for optional hardware
 * (spaceballs, dial boxes, tablets) expect, e.g. Open Inventor's SoXtSpaceball.
 */
#include <X11/Xlibint.h>
#include <X11/extensions/XInput.h>
#include <X11/extensions/XInput2.h>
#include <stdlib.h>

XExtensionVersion *XGetExtensionVersion(Display *dpy, _Xconst char *name)
{
    (void) dpy;
    (void) name;
    XExtensionVersion *ver = calloc(1, sizeof(*ver));
    if (ver)
        ver->present = False;
    return ver;
}

XDeviceInfo *XListInputDevices(Display *dpy, int *ndevices)
{
    (void) dpy;
    if (ndevices)
        *ndevices = 0;
    return NULL;
}

void XFreeDeviceList(XDeviceInfo *list)
{
    free(list);
}

XDevice *XOpenDevice(Display *dpy, XID id)
{
    (void) dpy;
    (void) id;
    return NULL;
}

int XCloseDevice(Display *dpy, XDevice *device)
{
    (void) dpy;
    (void) device;
    return Success;
}

int XSetDeviceValuators(Display *dpy,
                        XDevice *device,
                        int *valuators,
                        int first_valuator,
                        int num_valuators)
{
    (void) dpy;
    (void) device;
    (void) valuators;
    (void) first_valuator;
    (void) num_valuators;
    return BadRequest;
}

int XSelectExtensionEvent(Display *dpy,
                          Window w,
                          XEventClass *event_list,
                          int count)
{
    (void) dpy;
    (void) w;
    (void) event_list;
    (void) count;
    return Success;
}

/* XI2: always unsupported. XIQueryVersion fails with BadRequest, the same
 * answer a server without XInput 2 gives, and the rest are inert.
 */
Status XIQueryVersion(Display *dpy, int *major, int *minor)
{
    (void) dpy;
    (void) major;
    (void) minor;
    return BadRequest;
}

int XISelectEvents(Display *dpy, Window win, XIEventMask *masks, int num_masks)
{
    (void) dpy;
    (void) win;
    (void) masks;
    (void) num_masks;
    return BadRequest;
}

XIEventMask *XIGetSelectedEvents(Display *dpy, Window win, int *num_masks)
{
    (void) dpy;
    (void) win;
    if (num_masks)
        *num_masks = 0;
    return NULL;
}

XIDeviceInfo *XIQueryDevice(Display *dpy, int deviceid, int *ndevices)
{
    (void) dpy;
    (void) deviceid;
    if (ndevices)
        *ndevices = 0;
    return NULL;
}

void XIFreeDeviceInfo(XIDeviceInfo *info)
{
    (void) info;
}
