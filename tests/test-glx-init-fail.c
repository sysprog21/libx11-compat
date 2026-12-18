/*
 * Regression for the deferred EGL initialize path: if a provider loads but
 * eglInitialize fails, GLX must stop advertising itself.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <GL/glx.h>

#ifndef FAKE_EGL_PATH
#define FAKE_EGL_PATH "build/tests/libEGL-fake.so"
#endif

#define CHECK(cond, msg)                                                  \
    do {                                                                  \
        if (!(cond)) {                                                    \
            fprintf(stderr, "test-glx-init-fail FAIL: %s (%s:%d)\n", msg, \
                    __FILE__, __LINE__);                                  \
            exit(1);                                                      \
        }                                                                 \
    } while (0)

static void test_query_fbconfig_init_fail(void)
{
    Display *dpy = XOpenDisplay(NULL);
    CHECK(dpy != NULL, "child XOpenDisplay");
    int screen = DefaultScreen(dpy);
    int attribs[] = {GLX_RGBA, GLX_RED_SIZE, 8, None};
    XVisualInfo *vis = glXChooseVisual(dpy, screen, attribs);
    CHECK(vis != NULL, "child glXChooseVisual before deferred init");
    GLXContext ctx = glXCreateContext(dpy, vis, NULL, True);
    CHECK(ctx != NULL, "child lazy glXCreateContext before deferred init");

    int qval = -1;
    CHECK(glXQueryContext(dpy, ctx, GLX_SCREEN, &qval) == 0 && qval == screen,
          "glXQueryContext GLX_SCREEN succeeds before deferred init");
    qval = -1;
    CHECK(
        glXQueryContext(dpy, ctx, GLX_FBCONFIG_ID, &qval) == GLX_NO_EXTENSION &&
            qval == -1,
        "glXQueryContext GLX_FBCONFIG_ID returns GLX_NO_EXTENSION on "
        "deferred init failure");
    CHECK(!glXQueryExtension(dpy, NULL, NULL),
          "glXQueryExtension turns false after GLX_FBCONFIG_ID init failure");

    glXDestroyContext(dpy, ctx);
    XFree(vis);
    XCloseDisplay(dpy);
}

int main(void)
{
    setenv("LIBX11_COMPAT_EGL", FAKE_EGL_PATH, 1);
    setenv("FAKE_EGL_FAIL_INITIALIZE", "1", 1);

    /* Fork before XOpenDisplay (single-threaded, no SDL initialized yet) so
     * glXQueryContext(GLX_FBCONFIG_ID) can trigger deferred init failure in an
     * isolated process without disturbing the glXMakeCurrent path below. Flush
     * stdio first so exit(0) in the child runs LSan without duplicating output.
     */
    fflush(NULL);
    pid_t pid = fork();
    CHECK(pid >= 0, "fork for GLX_FBCONFIG_ID init-fail test");
    if (pid == 0) {
        test_query_fbconfig_init_fail();
        exit(0);
    }
    int status = 0;
    pid_t waited;
    do {
        waited = waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    CHECK(waited == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "child GLX_FBCONFIG_ID init-fail test passed");

    Display *dpy = XOpenDisplay(NULL);
    CHECK(dpy != NULL, "XOpenDisplay");
    int screen = DefaultScreen(dpy);

    int attribs[] = {GLX_RGBA, GLX_RED_SIZE, 8, None};
    XVisualInfo *vis = glXChooseVisual(dpy, screen, attribs);
    CHECK(vis != NULL, "glXChooseVisual works before deferred init");
    GLXContext ctx = glXCreateContext(dpy, vis, NULL, True);
    CHECK(ctx != NULL, "lazy glXCreateContext works before deferred init");

    Window win =
        XCreateSimpleWindow(dpy, RootWindow(dpy, screen), 0, 0, 16, 16, 0,
                            BlackPixel(dpy, screen), WhitePixel(dpy, screen));
    CHECK(win != None, "XCreateSimpleWindow");
    XMapWindow(dpy, win);
    XSync(dpy, False);

    int qval = -1;
    CHECK(glXQueryContext(dpy, ctx, GLX_SCREEN, &qval) == 0 && qval == screen,
          "glXQueryContext GLX_SCREEN does not force deferred init");
    CHECK(!glXMakeCurrent(dpy, win, ctx),
          "glXMakeCurrent fails on init failure");
    qval = -1;
    CHECK(glXQueryContext(dpy, ctx, GLX_SCREEN, &qval) == GLX_NO_EXTENSION &&
              qval == -1,
          "glXQueryContext returns GLX_NO_EXTENSION after init failure");
    CHECK(!glXQueryExtension(dpy, NULL, NULL),
          "glXQueryExtension turns false after init failure");
    CHECK(!glXQueryVersion(dpy, NULL, NULL),
          "glXQueryVersion turns false after init failure");
    CHECK(glXChooseVisual(dpy, screen, attribs) == NULL,
          "glXChooseVisual turns NULL after init failure");

    glXDestroyContext(dpy, ctx);
    XFree(vis);
    XDestroyWindow(dpy, win);
    XCloseDisplay(dpy);
    puts("test-glx-init-fail: ok");
    return 0;
}
