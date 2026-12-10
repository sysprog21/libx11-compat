#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdio.h>
#include <stdlib.h>

#define CHECK(c, m)                     \
    do {                                \
        if (!(c)) {                     \
            fprintf(stderr, "%s\n", m); \
            return 1;                   \
        }                               \
    } while (0)

int main(void)
{
    Display *dpy = XOpenDisplay(NULL);
    CHECK(dpy, "XOpenDisplay failed");
    int n = 0;
    GLXFBConfig *configs = glXChooseFBConfig(dpy, DefaultScreen(dpy), NULL, &n);
    CHECK(configs && n, "glXChooseFBConfig failed");
    XVisualInfo *vis = glXGetVisualFromFBConfig(dpy, configs[0]);
    CHECK(vis, "glXGetVisualFromFBConfig failed");
    int attrs[] = {GLX_CONTEXT_MAJOR_VERSION_ARB, 2,
                   GLX_CONTEXT_PROFILE_MASK_ARB,
                   GLX_CONTEXT_ES2_PROFILE_BIT_EXT, None};
    GLXContext ctx =
        glXCreateContextAttribsARB(dpy, configs[0], NULL, False, attrs);
    CHECK(ctx, "GLES context creation failed");
    Pixmap pix =
        XCreatePixmap(dpy, RootWindow(dpy, vis->screen), 16, 16, vis->depth);
    GC gc = XCreateGC(dpy, pix, 0, NULL);
    XSetForeground(dpy, gc, vis->red_mask);
    XFillRectangle(dpy, pix, gc, 0, 0, 16, 16);
    GLXPixmap glxpix = glXCreateGLXPixmap(dpy, vis, pix);
    CHECK(glxpix && glXMakeCurrent(dpy, glxpix, ctx), "pixmap bind failed");
    glViewport(0, 0, 16, 16);
    unsigned char pixel[4] = {0};
    glReadPixels(8, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    CHECK(pixel[0] == 255 && !pixel[1] && !pixel[2],
          "initial X pixmap contents missing on first bind");
    XSetForeground(dpy, gc, vis->red_mask);
    XFillRectangle(dpy, pix, gc, 0, 0, 16, 16);
    glXWaitX();
    glReadPixels(8, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    CHECK(pixel[0] == 255 && !pixel[1] && !pixel[2],
          "gl4es X-to-GL copy failed");
    CHECK(glGetError() == GL_NO_ERROR, "gl4es X-to-GL GL error");
    glClearColor(0, 0, 1, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    XSetForeground(dpy, gc, vis->green_mask);
    XFillRectangle(dpy, pix, gc, 1, 1, 1, 1);
    glXWaitX();
    glReadPixels(1, 14, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    CHECK(!pixel[0] && pixel[1] == 255 && !pixel[2],
          "partial X update missing after GL rendering");
    glReadPixels(8, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    CHECK(!pixel[0] && !pixel[1] && pixel[2] == 255,
          "partial X update discarded previous GL pixels");
    XSetForeground(dpy, gc, vis->red_mask);
    XFillRectangle(dpy, pix, gc, 0, 0, 16, 16);
    glXWaitX();
    Pixmap drawPix =
        XCreatePixmap(dpy, RootWindow(dpy, vis->screen), 16, 16, vis->depth);
    GC drawGc = XCreateGC(dpy, drawPix, 0, NULL);
    XSetForeground(dpy, drawGc, vis->green_mask);
    XFillRectangle(dpy, drawPix, drawGc, 0, 0, 16, 16);
    XFreeGC(dpy, drawGc);
    GLXPixmap drawGlx = glXCreateGLXPixmap(dpy, vis, drawPix);
    CHECK(drawGlx && glXMakeContextCurrent(dpy, glxpix, drawGlx, ctx),
          "first bind of separate read pixmap failed");
    glReadPixels(8, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    CHECK(!pixel[0] && pixel[1] == 255 && !pixel[2],
          "initial X contents missing from separate read pixmap");
    CHECK(drawGlx && glXMakeContextCurrent(dpy, drawGlx, glxpix, ctx),
          "gl4es distinct read/draw bind failed");
    XSetForeground(dpy, gc, vis->green_mask);
    XFillRectangle(dpy, pix, gc, 0, 0, 16, 16);
    glViewport(1, 2, 12, 13);
    glXWaitX();
    GLint viewport[4];
    glGetIntegerv(GL_VIEWPORT, viewport);
    CHECK(viewport[0] == 1 && viewport[1] == 2 && viewport[2] == 12 &&
              viewport[3] == 13,
          "gl4es viewport changed during upload");
    CHECK(glXGetCurrentDrawable() == drawGlx &&
              glXGetCurrentReadDrawable() == glxpix,
          "gl4es draw/read binding changed during upload");
    glReadPixels(8, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    CHECK(!pixel[0] && pixel[1] == 255 && !pixel[2],
          "gl4es X-to-GL distinct read pixmap copy failed");
    CHECK(glGetError() == GL_NO_ERROR, "gl4es distinct read/draw GL error");
    CHECK(glXMakeCurrent(dpy, glxpix, ctx), "gl4es rebind pixmap failed");
    glClearColor(0, 0, 1, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glXWaitGL();
    XImage *image = XGetImage(dpy, pix, 0, 0, 16, 16, AllPlanes, ZPixmap);
    CHECK(image &&
              (XGetPixel(image, 8, 8) & image->blue_mask) == image->blue_mask,
          "gl4es GL-to-X copy failed");
    XDestroyImage(image);
    Pixmap widePix =
        XCreatePixmap(dpy, RootWindow(dpy, vis->screen), 1025, 3, vis->depth);
    GLXPixmap wideGlx = glXCreateGLXPixmap(dpy, vis, widePix);
    CHECK(wideGlx && glXMakeCurrent(dpy, wideGlx, ctx),
          "wide pixmap bind failed");
    GC wideGc = XCreateGC(dpy, widePix, 0, NULL);
    XSetForeground(dpy, wideGc, vis->red_mask);
    XFillRectangle(dpy, widePix, wideGc, 0, 0, 1025, 3);
    XSetForeground(dpy, wideGc, vis->green_mask);
    XFillRectangle(dpy, widePix, wideGc, 512, 0, 1, 3);
    XSetForeground(dpy, wideGc, vis->blue_mask);
    XFillRectangle(dpy, widePix, wideGc, 1024, 0, 1, 3);
    glXWaitX();
    glReadPixels(511, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    CHECK(pixel[0] == 255 && !pixel[1] && !pixel[2],
          "first upload tile failed");
    glReadPixels(512, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    CHECK(!pixel[0] && pixel[1] == 255 && !pixel[2],
          "middle upload tile failed");
    glReadPixels(1024, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    CHECK(!pixel[0] && !pixel[1] && pixel[2] == 255, "last upload tile failed");
    glXMakeCurrent(dpy, None, NULL);
    glXDestroyGLXPixmap(dpy, wideGlx);
    XFreeGC(dpy, wideGc);
    XFreePixmap(dpy, widePix);
    glXDestroyGLXPixmap(dpy, drawGlx);
    XFreePixmap(dpy, drawPix);
    glXDestroyGLXPixmap(dpy, glxpix);
    glXDestroyContext(dpy, ctx);
    XFreeGC(dpy, gc);
    XFreePixmap(dpy, pix);
    XFree(vis);
    XFree(configs);
    XCloseDisplay(dpy);
    return 0;
}
