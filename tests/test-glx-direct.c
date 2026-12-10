/*
 * Direct desktop-GL path: Xlib + glX* from libx11-compat, gl* from GLVND's
 * libOpenGL (gl-only, no glX*), rendering on the system Mesa desktop context
 * that src/glx.c creates (CTX_API_AUTO -> EGL_OPENGL_API). No gl4es, no
 * libGL.so.1/libGLX in the process, so the legacy GL 1.x surface classic
 * scene-graph clients rely on (Open Inventor's picking, display lists, attrib
 * stack) runs on a real compatibility-profile implementation.
 *
 * Checks, each fatal: the context is desktop GL (not GLES), GL_SELECT returns
 * the pushed name, GL_FEEDBACK emits a polygon token, a display list drawn
 * inside glPushAttrib/glPopAttrib lands non-background pixels, and a GLXPixmap
 * (pbuffer-backed) renders and reads back.
 *
 * --once exits after the checks; without it the scene keeps redrawing so
 * scripts/glx-snapshot.sh can capture a frame.
 */
#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "../src/glx-pixel.h"

#define SIZE 256

#define CHECK(cond, msg)                                               \
    do {                                                               \
        if (!(cond)) {                                                 \
            fprintf(stderr, "test-glx-direct FAIL: %s (%s:%d)\n", msg, \
                    __FILE__, __LINE__);                               \
            exit(1);                                                   \
        }                                                              \
    } while (0)

static void drawScene(void)
{
    glBegin(GL_TRIANGLES);
    glColor3f(1, 0, 0);
    glVertex2f(-0.8f, -0.8f);
    glColor3f(0, 1, 0);
    glVertex2f(0.8f, -0.8f);
    glColor3f(0, 0, 1);
    glVertex2f(0.0f, 0.8f);
    glEnd();
}

static void clearBackground(void)
{
    glClearColor(0.2f, 0.2f, 0.2f, 1);
    glClear(GL_COLOR_BUFFER_BIT);
}

int main(int argc, char **argv)
{
    int once = argc > 1 && strcmp(argv[1], "--once") == 0;
    CHECK(glxPackChannel(255, 0x3ff00000UL) == 0x3ff00000UL,
          "10-bit channel full scale");
    CHECK(glxPackChannel(128, 0x3ff00000UL) == 0x20200000UL &&
              glxUnpackChannel(0x20200000UL, 0x3ff00000UL) == 128,
          "10-bit channel midpoint round trip");
    CHECK(glxPackChannel(128, 0x1fUL) == 16 &&
              glxUnpackChannel(16, 0x1fUL) == 132,
          "5-bit channel scaling");

    Display *dpy = XOpenDisplay(NULL);
    CHECK(dpy, "XOpenDisplay");
    int attrs[] = {GLX_RGBA, GLX_DOUBLEBUFFER, GLX_DEPTH_SIZE,
                   16,       GLX_ALPHA_SIZE,   8,
                   None};
    XVisualInfo *vi = glXChooseVisual(dpy, DefaultScreen(dpy), attrs);
    CHECK(vi, "glXChooseVisual (no EGL provider?)");

    Window root = RootWindow(dpy, vi->screen);
    XSetWindowAttributes swa = {0};
    swa.colormap = XCreateColormap(dpy, root, vi->visual, AllocNone);
    swa.event_mask = ExposureMask | StructureNotifyMask;
    Window win =
        XCreateWindow(dpy, root, 0, 0, SIZE, SIZE, 0, vi->depth, InputOutput,
                      vi->visual, CWColormap | CWEventMask, &swa);
    XStoreName(dpy, win, "test-glx-direct");
    XMapWindow(dpy, win);

    GLXContext ctx = glXCreateContext(dpy, vi, NULL, True);
    CHECK(ctx, "glXCreateContext");
    CHECK(glXMakeCurrent(dpy, win, ctx), "glXMakeCurrent");

    const char *vendor = (const char *) glGetString(GL_VENDOR);
    const char *renderer = (const char *) glGetString(GL_RENDERER);
    const char *version = (const char *) glGetString(GL_VERSION);
    CHECK(version, "glGetString(GL_VERSION) (gl* not bound to the context?)");
    printf("GL_VENDOR   = %s\nGL_RENDERER = %s\nGL_VERSION  = %s\n",
           vendor ? vendor : "?", renderer ? renderer : "?", version);
    CHECK(strncmp(version, "OpenGL ES", 9) != 0,
          "context is GLES, expected desktop GL");
    CHECK(!renderer || !strstr(renderer, "gl4es"),
          "renderer is gl4es, expected the direct path");
    glViewport(0, 0, SIZE, SIZE);

    GLuint sel[64];
    glSelectBuffer(64, sel);
    glRenderMode(GL_SELECT);
    glInitNames();
    glPushName(42);
    drawScene();
    GLint hits = glRenderMode(GL_RENDER);
    printf("GL_SELECT   hits=%d name=%u\n", hits, hits > 0 ? sel[3] : 0);
    CHECK(hits == 1 && sel[0] == 1 && sel[3] == 42, "GL_SELECT hit record");

    GLfloat fb[256];
    glFeedbackBuffer(256, GL_2D, fb);
    glRenderMode(GL_FEEDBACK);
    drawScene();
    GLint nfb = glRenderMode(GL_RENDER);
    printf("GL_FEEDBACK values=%d\n", nfb);
    CHECK(nfb > 0 && fb[0] == GL_POLYGON_TOKEN, "GL_FEEDBACK polygon token");

    GLuint list = glGenLists(1);
    CHECK(list != 0, "glGenLists");
    glNewList(list, GL_COMPILE);
    drawScene();
    glEndList();

    glClearColor(0, 0, 0, 1);
    glPushAttrib(GL_COLOR_BUFFER_BIT);
    clearBackground();
    glCallList(list);
    glPopAttrib();
    GLfloat restored[4];
    glGetFloatv(GL_COLOR_CLEAR_VALUE, restored);
    CHECK(restored[0] == 0 && restored[3] == 1, "glPopAttrib clear color");

    unsigned char px[4] = {0};
    glReadPixels(SIZE / 2, SIZE / 2 - 28, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    printf("triangle px = %u,%u,%u\n", px[0], px[1], px[2]);
    CHECK(!(px[0] == 51 && px[1] == 51 && px[2] == 51),
          "display list drew nothing over the background");
    CHECK(glGetError() == GL_NO_ERROR, "glGetError");

    /* GLX 1.0 pixmap drawable (pbuffer-backed), the SoOffscreenRenderer path.
     */
    Pixmap xpix = XCreatePixmap(dpy, root, 64, 64, (unsigned) vi->depth);
    GC initialGc = XCreateGC(dpy, xpix, 0, NULL);
    CHECK(initialGc, "create initial pixmap GC");
    XSetForeground(dpy, initialGc, vi->red_mask);
    XFillRectangle(dpy, xpix, initialGc, 0, 0, 64, 64);
    XFreeGC(dpy, initialGc);
    GLXPixmap glxpix = glXCreateGLXPixmap(dpy, vi, xpix);
    CHECK(glxpix != None, "glXCreateGLXPixmap");
    GLXContext pixCtx = glXCreateContext(dpy, vi, NULL, False);
    CHECK(pixCtx && glXMakeCurrent(dpy, glxpix, pixCtx),
          "glXMakeCurrent on a GLXPixmap");
    glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    CHECK(px[0] == 255 && !px[1] && !px[2],
          "initial X pixmap contents visible on first bind");
    glEnable(GL_SCISSOR_TEST);
    glScissor(0, 0, 16, 16);
    glClearColor(0, 0, 1, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glDisable(GL_SCISSOR_TEST);
    glXWaitGL();
    XImage *initialImage =
        XGetImage(dpy, xpix, 0, 0, 64, 64, AllPlanes, ZPixmap);
    CHECK(initialImage &&
              (XGetPixel(initialImage, 32, 32) & initialImage->red_mask) ==
                  initialImage->red_mask &&
              (XGetPixel(initialImage, 4, 60) & initialImage->blue_mask) ==
                  initialImage->blue_mask,
          "partial GL updates preserve the preexisting X pixmap");
    XDestroyImage(initialImage);
    glViewport(0, 0, 64, 64);
    glClearColor(0, 0, 1, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glFinish();
    Pixmap readTarget = XCreatePixmap(dpy, root, 1, 1, (unsigned) vi->depth);
    GC readGc = XCreateGC(dpy, readTarget, 0, NULL);
    CHECK(readGc, "create GC for read-only pixmap operation");
    XCopyPlane(dpy, xpix, readTarget, readGc, 32, 32, 1, 1, 0, 0,
               1UL << __builtin_ctzl(vi->red_mask));
    XFreeGC(dpy, readGc);
    XFreePixmap(dpy, readTarget);
    glXWaitX(); /* No intervening X drawing: this must not undo the GL clear. */
    glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    printf("GLXPixmap px = %u,%u,%u\n", px[0], px[1], px[2]);
    CHECK(px[0] == 0 && px[1] == 0 && px[2] == 255, "GLXPixmap clear color");
    GC sameColorGc = XCreateGC(dpy, xpix, 0, NULL);
    CHECK(sameColorGc, "create GC for same-color X drawing");
    XSetForeground(dpy, sameColorGc, vi->red_mask);
    XFillRectangle(dpy, xpix, sameColorGc, 32, 32, 1, 1);
    XFreeGC(dpy, sameColorGc);
    glXWaitX();
    glReadPixels(32, 31, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    CHECK(px[0] == 255 && !px[1] && !px[2],
          "same-color X drawing is imported after glXWaitX");
    glReadPixels(40, 40, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    CHECK(!px[0] && !px[1] && px[2] == 255,
          "partial X drawing preserves earlier GL pixels outside its region");
    glClearColor(0, 0, 1, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    CHECK(glXMakeContextCurrent(dpy, glxpix, win, pixCtx),
          "bind different pixmap draw and window read surfaces");
    glPixelStorei(GL_PACK_ALIGNMENT, 8);
    glPixelStorei(GL_PACK_ROW_LENGTH, 128);
    glPixelStorei(GL_PACK_SKIP_ROWS, 2);
    glPixelStorei(GL_PACK_SKIP_PIXELS, 3);
    void (*bindBuffer)(GLenum, GLuint) = (void (*)(
        GLenum, GLuint)) glXGetProcAddressARB((const GLubyte *) "glBindBuffer");
    void (*genBuffers)(GLsizei, GLuint *) =
        (void (*)(GLsizei, GLuint *)) glXGetProcAddressARB(
            (const GLubyte *) "glGenBuffers");
    void (*bufferData)(GLenum, GLsizeiptr, const void *, GLenum) = (void (*)(
        GLenum, GLsizeiptr, const void *,
        GLenum)) glXGetProcAddressARB((const GLubyte *) "glBufferData");
    void (*deleteBuffers)(GLsizei, const GLuint *) =
        (void (*)(GLsizei, const GLuint *)) glXGetProcAddressARB(
            (const GLubyte *) "glDeleteBuffers");
    void (*bindFramebuffer)(GLenum, GLuint) =
        (void (*)(GLenum, GLuint)) glXGetProcAddressARB(
            (const GLubyte *) "glBindFramebuffer");
    void (*genFramebuffers)(GLsizei, GLuint *) =
        (void (*)(GLsizei, GLuint *)) glXGetProcAddressARB(
            (const GLubyte *) "glGenFramebuffers");
    void (*deleteFramebuffers)(GLsizei, const GLuint *) =
        (void (*)(GLsizei, const GLuint *)) glXGetProcAddressARB(
            (const GLubyte *) "glDeleteFramebuffers");
    CHECK(bindBuffer && genBuffers && bufferData && deleteBuffers,
          "pixel buffer object entry points");
    CHECK(bindFramebuffer && genFramebuffers && deleteFramebuffers,
          "FBO entry points");
    GLuint packBuffer;
    genBuffers(1, &packBuffer);
    bindBuffer(GL_PIXEL_PACK_BUFFER, packBuffer);
    bufferData(GL_PIXEL_PACK_BUFFER, 16, NULL, GL_STREAM_READ);
    GLuint readFramebuffer;
    genFramebuffers(1, &readFramebuffer);
    bindFramebuffer(GL_READ_FRAMEBUFFER, readFramebuffer);
    glXWaitGL();
    GLint packValue;
    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &packValue);
    CHECK((GLuint) packValue == packBuffer, "glXWaitGL preserves pack buffer");
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &packValue);
    CHECK((GLuint) packValue == readFramebuffer,
          "glXWaitGL preserves read framebuffer");
    CHECK(glGetError() == GL_NO_ERROR, "glXWaitGL reads into client memory");
    bindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    deleteFramebuffers(1, &readFramebuffer);
    bindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    deleteBuffers(1, &packBuffer);
    glGetIntegerv(GL_PACK_ALIGNMENT, &packValue);
    CHECK(packValue == 8, "glXWaitGL preserves pack alignment");
    glGetIntegerv(GL_PACK_ROW_LENGTH, &packValue);
    CHECK(packValue == 128, "glXWaitGL preserves pack row length");
    glGetIntegerv(GL_PACK_SKIP_ROWS, &packValue);
    CHECK(packValue == 2, "glXWaitGL preserves pack skip rows");
    glGetIntegerv(GL_PACK_SKIP_PIXELS, &packValue);
    CHECK(packValue == 3, "glXWaitGL preserves pack skip pixels");
    CHECK(glXGetCurrentReadDrawable() == win,
          "glXWaitGL preserves read drawable");
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glPixelStorei(GL_PACK_ROW_LENGTH, 0);
    glPixelStorei(GL_PACK_SKIP_ROWS, 0);
    glPixelStorei(GL_PACK_SKIP_PIXELS, 0);
    XImage *pixImage = XGetImage(dpy, xpix, 0, 0, 64, 64, AllPlanes, ZPixmap);
    CHECK(pixImage, "XGetImage on the underlying pixmap");
    CHECK((XGetPixel(pixImage, 32, 32) &
           (pixImage->red_mask | pixImage->green_mask | pixImage->blue_mask)) ==
                  pixImage->blue_mask &&
              pixImage->blue_mask != 0,
          "GLXPixmap rendering visible to X after glXWaitGL");
    XDestroyImage(pixImage);
    CHECK(glXMakeCurrent(dpy, win, pixCtx), "unbind pixmap before X update");
    GC pixGc = XCreateGC(dpy, xpix, 0, NULL);
    CHECK(pixGc, "create pixmap GC");
    XSetForeground(dpy, pixGc, vi->red_mask);
    XFillRectangle(dpy, xpix, pixGc, 0, 0, 64, 64);
    XFreeGC(dpy, pixGc);
    CHECK(glXMakeCurrent(dpy, glxpix, pixCtx), "bind pixmap for X-to-GL test");
    glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    CHECK(!px[0] && !px[1] && px[2] == 255,
          "rebinding does not import X changes before glXWaitX");
    GLuint unpackBuffer, framebuffer;
    genBuffers(1, &unpackBuffer);
    bindBuffer(GL_PIXEL_UNPACK_BUFFER, unpackBuffer);
    bufferData(GL_PIXEL_UNPACK_BUFFER, 16, NULL, GL_STREAM_DRAW);
    genFramebuffers(1, &framebuffer);
    bindFramebuffer(GL_DRAW_FRAMEBUFFER, framebuffer);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 128);
    glXWaitX();
    glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &packValue);
    CHECK((GLuint) packValue == unpackBuffer,
          "glXWaitX preserves unpack buffer");
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &packValue);
    CHECK((GLuint) packValue == framebuffer,
          "glXWaitX preserves draw framebuffer");
    glGetIntegerv(GL_UNPACK_ROW_LENGTH, &packValue);
    CHECK(packValue == 128, "glXWaitX preserves unpack row length");
    bindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    deleteFramebuffers(1, &framebuffer);
    bindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    deleteBuffers(1, &unpackBuffer);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    CHECK(px[0] == 255 && px[1] == 0 && px[2] == 0,
          "X pixmap rendering visible to GL after glXWaitX");
    CHECK(glGetError() == GL_NO_ERROR, "glXWaitX GL state");
    CHECK(glXMakeContextCurrent(dpy, win, glxpix, pixCtx),
          "bind pixmap as read drawable");
    pixGc = XCreateGC(dpy, xpix, 0, NULL);
    CHECK(pixGc, "create second pixmap GC");
    XSetForeground(dpy, pixGc, vi->green_mask);
    XFillRectangle(dpy, xpix, pixGc, 0, 0, 64, 64);
    XFreeGC(dpy, pixGc);
    glXWaitX();
    glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    CHECK(px[0] == 0 && px[1] == 255 && px[2] == 0,
          "glXWaitX updates a distinct read pixmap");
    CHECK(
        glXGetCurrentDrawable() == win && glXGetCurrentReadDrawable() == glxpix,
        "glXWaitX preserves draw and read bindings");
    CHECK(glGetError() == GL_NO_ERROR, "glXWaitX separate read drawable");
    CHECK(glXMakeCurrent(dpy, glxpix, pixCtx), "bind pixmap for unbind test");
    glClearColor(0, 0, 1, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    CHECK(glXMakeCurrent(dpy, win, ctx), "glXMakeCurrent back to the window");
    glXDestroyContext(dpy, pixCtx);
    glXDestroyGLXPixmap(dpy, glxpix);
    pixImage = XGetImage(dpy, xpix, 0, 0, 64, 64, AllPlanes, ZPixmap);
    CHECK(pixImage, "read pixmap after unbind and destroy");
    CHECK((XGetPixel(pixImage, 32, 32) & pixImage->blue_mask) ==
              pixImage->blue_mask,
          "pixmap GL contents preserved after unbind and destroy");
    XDestroyImage(pixImage);
    XFreePixmap(dpy, xpix);
    Pixmap depth32 = XCreatePixmap(dpy, root, 8, 8, 32);
    GLXPixmap glxDepth32 = glXCreateGLXPixmap(dpy, vi, depth32);
    CHECK(glxDepth32 != None, "create non-default-depth GLXPixmap");
    pixCtx = glXCreateContext(dpy, vi, NULL, False);
    CHECK(pixCtx && glXMakeCurrent(dpy, glxDepth32, pixCtx),
          "bind non-default-depth GLXPixmap");
    glClearColor(0, 0, 1, 0.5f);
    glClear(GL_COLOR_BUFFER_BIT);
    glXWaitGL();
    pixImage = XGetImage(dpy, depth32, 0, 0, 8, 8, AllPlanes, ZPixmap);
    CHECK(pixImage && pixImage->depth == 32, "read non-default-depth pixmap");
    CHECK((XGetPixel(pixImage, 4, 4) & pixImage->blue_mask) ==
              pixImage->blue_mask,
          "GL rendering visible in non-default-depth pixmap");
    unsigned long alphaMask =
        0xffffffffUL &
        ~(pixImage->red_mask | pixImage->green_mask | pixImage->blue_mask);
    unsigned long alpha =
        (XGetPixel(pixImage, 4, 4) & alphaMask) >> __builtin_ctzl(alphaMask);
    unsigned long alphaPixel = XGetPixel(pixImage, 4, 4);
    GLint alphaBits;
    glGetIntegerv(GL_ALPHA_BITS, &alphaBits);
    CHECK(alphaBits >= 8 && alpha >= 127 && alpha <= 128,
          "32-bit pixmap preserves GL alpha");
    XDestroyImage(pixImage);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    GC alphaGc = XCreateGC(dpy, depth32, 0, NULL);
    CHECK(alphaGc, "create GC for 32-bit X update");
    XSetForeground(dpy, alphaGc, alphaPixel);
    XFillRectangle(dpy, depth32, alphaGc, 0, 0, 8, 8);
    XFreeGC(dpy, alphaGc);
    glXWaitX();
    glReadPixels(4, 4, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    CHECK(px[2] == 255 && px[3] >= 127 && px[3] <= 128,
          "32-bit pixmap X-to-GL preserves alpha");
    CHECK(glXMakeCurrent(dpy, win, ctx), "unbind non-default-depth GLXPixmap");
    glXDestroyContext(dpy, pixCtx);
    glXDestroyGLXPixmap(dpy, glxDepth32);
    XFreePixmap(dpy, depth32);
    Pixmap destroyedCtxPixmap =
        XCreatePixmap(dpy, root, 8, 8, (unsigned) vi->depth);
    GLXPixmap destroyedCtxGlx = glXCreateGLXPixmap(dpy, vi, destroyedCtxPixmap);
    pixCtx = glXCreateContext(dpy, vi, NULL, False);
    CHECK(destroyedCtxGlx && pixCtx &&
              glXMakeCurrent(dpy, destroyedCtxGlx, pixCtx),
          "bind pixmap before destroying its current context");
    glClearColor(0, 1, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glXDestroyContext(dpy, pixCtx);
    glXDestroyGLXPixmap(dpy, destroyedCtxGlx);
    pixImage =
        XGetImage(dpy, destroyedCtxPixmap, 0, 0, 8, 8, AllPlanes, ZPixmap);
    CHECK(pixImage && (XGetPixel(pixImage, 4, 4) & pixImage->green_mask) ==
                          pixImage->green_mask,
          "pixmap contents preserved when current context is destroyed");
    XDestroyImage(pixImage);
    XFreePixmap(dpy, destroyedCtxPixmap);
    CHECK(glXMakeCurrent(dpy, win, ctx),
          "restore window after context destruction");
    Pixmap pendingPixmap = XCreatePixmap(dpy, root, 8, 8, (unsigned) vi->depth);
    GLXPixmap pendingGlx = glXCreateGLXPixmap(dpy, vi, pendingPixmap);
    pixCtx = glXCreateContext(dpy, vi, NULL, False);
    CHECK(pendingGlx && pixCtx && glXMakeCurrent(dpy, pendingGlx, pixCtx),
          "bind pixmap before pending X writes");
    glClearColor(0, 0, 1, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    GC pendingGc = XCreateGC(dpy, pendingPixmap, 0, NULL);
    CHECK(pendingGc, "create GC for pending X writes");
    XSetForeground(dpy, pendingGc, vi->green_mask);
    XFillRectangle(dpy, pendingPixmap, pendingGc, 0, 0, 1, 1);
    XFreeGC(dpy, pendingGc);
    CHECK(glXMakeCurrent(dpy, win, ctx), "unbind pixmap with pending X writes");
    glXDestroyGLXPixmap(dpy, pendingGlx);
    glXDestroyContext(dpy, pixCtx);
    pixImage = XGetImage(dpy, pendingPixmap, 0, 0, 8, 8, AllPlanes, ZPixmap);
    CHECK(pixImage &&
              (XGetPixel(pixImage, 0, 0) & pixImage->green_mask) ==
                  pixImage->green_mask &&
              (XGetPixel(pixImage, 4, 4) & pixImage->blue_mask) ==
                  pixImage->blue_mask,
          "unbind preserves pending partial X writes and previous GL pixels");
    XDestroyImage(pixImage);
    XFreePixmap(dpy, pendingPixmap);

    /* GLX keeps a GLXPixmap usable after the X pixmap is freed: binding,
     * rendering, WaitGL and destroy must all still work (nothing to copy back).
     */
    Pixmap freedPixmap = XCreatePixmap(dpy, root, 8, 8, (unsigned) vi->depth);
    GLXPixmap freedGlx = glXCreateGLXPixmap(dpy, vi, freedPixmap);
    CHECK(freedGlx != None, "glXCreateGLXPixmap before XFreePixmap");
    XFreePixmap(dpy, freedPixmap);
    pixCtx = glXCreateContext(dpy, vi, NULL, False);
    CHECK(pixCtx && glXMakeCurrent(dpy, freedGlx, pixCtx),
          "glXMakeCurrent on a GLXPixmap whose X pixmap was freed");
    glClearColor(1, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glXWaitGL();
    glXWaitX();
    glReadPixels(4, 4, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    CHECK(px[0] == 255 && px[1] == 0 && px[2] == 0,
          "GLXPixmap still renders after its X pixmap was freed");
    CHECK(glGetError() == GL_NO_ERROR, "glGetError after freed-pixmap sync");
    CHECK(glXMakeCurrent(dpy, win, ctx), "unbind freed-pixmap GLXPixmap");
    glXDestroyGLXPixmap(dpy, freedGlx);
    glXDestroyContext(dpy, pixCtx);
    fflush(stdout);

    if (once) {
        glXMakeCurrent(dpy, None, NULL);
        glXDestroyContext(dpy, ctx);
        XCloseDisplay(dpy);
        printf("test-glx-direct: OK\n");
        return 0;
    }

    for (;;) {
        while (XPending(dpy)) {
            XEvent ev;
            XNextEvent(dpy, &ev);
        }
        clearBackground();
        glCallList(list);
        glXSwapBuffers(dpy, win);
        usleep(16000);
    }
}
