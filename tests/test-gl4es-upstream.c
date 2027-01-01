#include <GL/gl.h>
#include <GL/glx.h>
#include <X11/Xlib.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

#define CHECK(condition, message)                                  \
    do {                                                           \
        if (!(condition)) {                                        \
            fprintf(stderr, "test-gl4es-upstream: %s\n", message); \
            failures++;                                            \
        }                                                          \
    } while (0)

int main(void)
{
    Display *dpy = XOpenDisplay(NULL);
    if (!dpy) {
        fprintf(stderr, "test-gl4es-upstream: XOpenDisplay failed\n");
        return 1;
    }
    int count = 0;
    const int configAttrs[] = {
        GLX_RED_SIZE, 8, GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, None};
    GLXFBConfig *configs =
        glXChooseFBConfig(dpy, DefaultScreen(dpy), configAttrs, &count);
    if (!configs || !count) {
        fprintf(stderr, "test-gl4es-upstream: no matching GLXFBConfig\n");
        XCloseDisplay(dpy);
        return 1;
    }
    const int contextAttrs[] = {GLX_CONTEXT_MAJOR_VERSION_ARB, 2,
                                GLX_CONTEXT_PROFILE_MASK_ARB,
                                GLX_CONTEXT_ES2_PROFILE_BIT_EXT, None};
    GLXContext ctx =
        glXCreateContextAttribsARB(dpy, configs[0], NULL, False, contextAttrs);
    const int surfaceAttrs[] = {GLX_PBUFFER_WIDTH, 32, GLX_PBUFFER_HEIGHT, 32,
                                None};
    GLXPbuffer surface = glXCreatePbuffer(dpy, configs[0], surfaceAttrs);
    if (!ctx || !surface || !glXMakeCurrent(dpy, surface, ctx)) {
        fprintf(stderr,
                "test-gl4es-upstream: ES2 context/pbuffer setup failed\n");
        XFree(configs);
        XCloseDisplay(dpy);
        return 1;
    }
    const char *vendor = (const char *) glGetString(GL_VENDOR);
    CHECK(vendor && strstr(vendor, "GL4ES"),
          "test did not bind the gl4es translator");

    GLint values[4];
    glGetTexEnviv(GL_TEXTURE_ENV, GL_COMBINE_RGB, values);
    CHECK(values[0] == GL_MODULATE,
          "initial RGB texture combine is not modulate");
    glGetTexEnviv(GL_TEXTURE_ENV, GL_COMBINE_ALPHA, values);
    CHECK(values[0] == GL_MODULATE,
          "initial alpha texture combine is not modulate");
    GLboolean colorMask[4] = {0};
    glColorMask(GL_TRUE, GL_FALSE, GL_TRUE, GL_FALSE);
    glGetBooleanv(GL_COLOR_WRITEMASK, colorMask);
    CHECK(colorMask[0] && !colorMask[1] && colorMask[2] && !colorMask[3],
          "boolean getter did not preserve vector state");
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    GLboolean vector[17];
    memset(vector, 0x7f, sizeof(vector));
    glColor4f(0, 0.5f, 0, 1);
    glGetBooleanv(GL_CURRENT_COLOR, vector);
    GLenum queryError = glGetError();
    CHECK(!vector[0] && vector[1] && !vector[2] && vector[3] &&
              vector[4] == 0x7f && queryError == GL_NO_ERROR,
          "boolean current color did not return four emulated components");
    const GLfloat ambient[] = {0, 0.25f, 1, 0};
    glLightModelfv(GL_LIGHT_MODEL_AMBIENT, ambient);
    memset(vector, 0x7f, sizeof(vector));
    glGetBooleanv(GL_LIGHT_MODEL_AMBIENT, vector);
    queryError = glGetError();
    CHECK(!vector[0] && vector[1] && vector[2] && !vector[3] &&
              vector[4] == 0x7f && queryError == GL_NO_ERROR,
          "boolean light-model ambient did not use emulated state");
    glNormal3f(0, -1, 0);
    memset(vector, 0x7f, sizeof(vector));
    glGetBooleanv(GL_CURRENT_NORMAL, vector);
    queryError = glGetError();
    CHECK(!vector[0] && vector[1] && !vector[2] && vector[3] == 0x7f &&
              queryError == GL_NO_ERROR,
          "boolean current normal did not return three components");
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    memset(vector, 0x7f, sizeof(vector));
    glGetBooleanv(GL_MODELVIEW_MATRIX, vector);
    Bool matrixOk = vector[16] == 0x7f;
    for (int i = 0; i < 16; i++)
        matrixOk = matrixOk && vector[i] == ((i % 5) == 0);
    queryError = glGetError();
    CHECK(matrixOk && queryError == GL_NO_ERROR,
          "boolean modelview matrix did not return all components");

    /* Untracked desktop raster state fails explicitly instead of being
     * forwarded to GLES.
     */
    while (glGetError() != GL_NO_ERROR)
        ;
    glGetBooleanv(GL_CURRENT_RASTER_POSITION, vector);
    CHECK(glGetError() == GL_INVALID_ENUM,
          "untracked boolean raster position did not report GL_INVALID_ENUM");
    glGetBooleanv(GL_CURRENT_RASTER_TEXTURE_COORDS, vector);
    CHECK(glGetError() == GL_INVALID_ENUM,
          "untracked boolean raster state did not report GL_INVALID_ENUM");
    glViewport(0, 0, 32, 32);
    glViewport(-3, -4, 32, 32);
    glViewport(0, 0, 32, 32);
    glGetIntegerv(GL_VIEWPORT, values);
    CHECK(
        values[0] == 0 && values[1] == 0 && values[2] == 32 && values[3] == 32,
        "viewport was not restored after a negative origin");
    glScissor(0, 0, 32, 32);
    glScissor(-5, -6, 32, 32);
    glScissor(0, 0, 32, 32);
    glGetIntegerv(GL_SCISSOR_BOX, values);
    CHECK(
        values[0] == 0 && values[1] == 0 && values[2] == 32 && values[3] == 32,
        "scissor was not restored after a negative origin");

    glActiveTexture(GL_TEXTURE1);
    glGetIntegerv(GL_ACTIVE_TEXTURE, values);
    CHECK(values[0] == GL_TEXTURE1,
          "active texture query ignored tracked state");
    glClientActiveTexture(GL_TEXTURE1);
    glGetIntegerv(GL_CLIENT_ACTIVE_TEXTURE, values);
    CHECK(values[0] == GL_TEXTURE1,
          "client active texture query ignored tracked state");
    glActiveTexture(GL_TEXTURE0);
    glClientActiveTexture(GL_TEXTURE0);
    while (glGetError() != GL_NO_ERROR) {
    }

    void (*genRenderbuffers)(GLsizei, GLuint *) =
        dlsym(RTLD_DEFAULT, "glGenRenderbuffers");
    void (*bindRenderbuffer)(GLenum, GLuint) =
        dlsym(RTLD_DEFAULT, "glBindRenderbuffer");

    /* gl4es declares the names non-const, so match it for UBSan's type check.
     */
    void (*deleteRenderbuffers)(GLsizei, GLuint *) =
        dlsym(RTLD_DEFAULT, "glDeleteRenderbuffers");
    CHECK(genRenderbuffers && bindRenderbuffer && deleteRenderbuffers,
          "renderbuffer entry points unavailable");
    if (genRenderbuffers && bindRenderbuffer && deleteRenderbuffers) {
        GLuint buffer = 0;
        genRenderbuffers(1, &buffer);
        bindRenderbuffer(0x8D41 /* GL_RENDERBUFFER */, buffer);
        bindRenderbuffer(0x8D41, 0);
        CHECK(glGetError() == GL_NO_ERROR, "unbind renderbuffer zero failed");
        bindRenderbuffer(0x1234, 0);
        CHECK(glGetError() == GL_INVALID_ENUM,
              "invalid renderbuffer target accepted");
        deleteRenderbuffers(1, &buffer);
    }
    while (glGetError() != GL_NO_ERROR) {
    }

    glTexParameterf(GL_TEXTURE_2D, 0x84FE /* GL_TEXTURE_MAX_ANISOTROPY_EXT */,
                    1.0f);
    CHECK(glGetError() == GL_NO_ERROR,
          "default anisotropy rejected without extension");
    glTexParameterf(GL_TEXTURE_2D, 0x84FE, 0.5f);
    CHECK(glGetError() == GL_INVALID_VALUE,
          "anisotropy below one was not rejected");
    GLfloat anisotropy = 0;
    glGetTexLevelParameterfv(GL_TEXTURE_2D, 0, 0x84FE, &anisotropy);
    CHECK(glGetError() == GL_NO_ERROR && anisotropy == 1.0f,
          "unavailable anisotropy did not report its default");

    glViewport(0, 0, 32, 32);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glColor4f(1, 1, 1, 1);
    glRasterPos2f(-1, -1);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    const GLubyte bitmap[] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    glBitmap(8, 8, 4, 0, 0, 0, bitmap);
    glFinish();
    CHECK(glGetError() == GL_NO_ERROR, "bitmap blit generated a GL error");
    GLubyte pixel[4] = {0};
    glReadPixels(1, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    CHECK(pixel[0] > 200 && pixel[1] > 200 && pixel[2] > 200,
          "left-clipped bitmap did not draw inside viewport");
    glReadPixels(5, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    CHECK(!pixel[0] && !pixel[1] && !pixel[2],
          "left-clipped bitmap drew outside its visible width");
    glClear(GL_COLOR_BUFFER_BIT);
    glRasterPos2f(-1, -1);
    glPixelTransferf(GL_RED_SCALE, 0.5f);
    glBitmap(8, 8, 4, 0, 0, 0, bitmap);
    glFinish();
    glReadPixels(1, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    CHECK(
        pixel[0] >= 126 && pixel[0] <= 129 && pixel[1] > 200 && pixel[2] > 200,
        "left-clipped bitmap with pixel transfer drew incorrect colors");
    glPixelTransferf(GL_RED_SCALE, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glRasterPos2f(-1, -1);
    glPixelZoom(2, 2);
    glBitmap(8, 8, 0, 0, 0, 0, bitmap);
    glFinish();
    glReadPixels(12, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    CHECK(!pixel[0] && !pixel[1] && !pixel[2],
          "glPixelZoom incorrectly scaled glBitmap");
    glPixelZoom(1, 1);

    void (*genBuffers)(GLsizei, GLuint *) = dlsym(RTLD_DEFAULT, "glGenBuffers");
    void (*bindBuffer)(GLenum, GLuint) = dlsym(RTLD_DEFAULT, "glBindBuffer");
    void (*bufferData)(GLenum, GLsizeiptr, const void *, GLenum) =
        dlsym(RTLD_DEFAULT, "glBufferData");
    void (*deleteBuffers)(GLsizei, const GLuint *) =
        dlsym(RTLD_DEFAULT, "glDeleteBuffers");
    CHECK(genBuffers && bindBuffer && bufferData && deleteBuffers,
          "vertex buffer entry points unavailable");
    GLuint vbo = 0;
    if (genBuffers && bindBuffer && bufferData && deleteBuffers) {
        static const GLfloat triangle[] = {-1, -1, 1, -1, 0, 1};
        genBuffers(1, &vbo);
        bindBuffer(GL_ARRAY_BUFFER, vbo);
        bufferData(GL_ARRAY_BUFFER, sizeof(triangle), triangle, GL_STATIC_DRAW);
        glEnableClientState(GL_VERTEX_ARRAY);
        glVertexPointer(2, GL_FLOAT, 0, NULL);
    }
    glClear(GL_COLOR_BUFFER_BIT);
    glRasterPos2f(-1, -1);
    glBitmap(8, 8, 16, 0, 20, 0, bitmap); /* Fully clipped, but moves right. */
    glBitmap(8, 8, 0, 0, 0, 0, bitmap);
    glFinish();
    glReadPixels(21, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    CHECK(pixel[0] > 200 && pixel[1] > 200 && pixel[2] > 200,
          "fully clipped bitmap did not advance raster position");
    glReadPixels(1, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    CHECK(!pixel[0] && !pixel[1] && !pixel[2],
          "fully clipped bitmap wrote outside the viewport");
    glBitmap(-1, 8, 0, 0, 0, 0, bitmap);
    CHECK(glGetError() == GL_INVALID_VALUE,
          "negative bitmap width was not rejected");
    if (vbo) {
        glGetIntegerv(GL_ARRAY_BUFFER_BINDING, values);
        CHECK((GLuint) values[0] == vbo,
              "bitmap blit changed application VBO binding");
        glClear(GL_COLOR_BUFFER_BIT);
        glColor4f(1, 0, 0, 1);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glFinish();
        glReadPixels(16, 12, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
        CHECK(pixel[0] > 200 && pixel[1] < 20 && pixel[2] < 20,
              "application VBO rendering failed after bitmap blit");
        CHECK(glGetError() == GL_NO_ERROR,
              "GL error after application VBO rendering");
        GLuint texture = 0;
        const GLubyte texel[] = {128, 255, 255, 255};
        glGenTextures(1, &texture);
        glBindTexture(GL_TEXTURE_2D, texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glEnable(GL_TEXTURE_2D);
        glColor4f(1, 1, 1, 1);
        glTexCoord2f(0.9f, 0.75f); /* Last texel of the second row. */
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 5, 2, 0, GL_RGB,
                     GL_UNSIGNED_BYTE, NULL);
        const GLenum stores[] = {
            GL_PACK_ALIGNMENT,     GL_PACK_ROW_LENGTH,  GL_PACK_SKIP_PIXELS,
            GL_PACK_SKIP_ROWS,     GL_UNPACK_ALIGNMENT, GL_UNPACK_ROW_LENGTH,
            GL_UNPACK_SKIP_PIXELS, GL_UNPACK_SKIP_ROWS,
        };

        /* Five texels make 15 byte RGB and 20 byte RGBA rows: pack alignment 8
         * pads them while unpack alignment 1 keeps them tight, so a leaked
         * alignment skews the second row.
         */
        const GLint settings[] = {8, 11, 2, 1, 1, 9, 1, 2};
        for (int full = 0; full < 2; ++full) {
            if (full) {
                glClearColor(0, 1, 0, 1);
                glClear(GL_COLOR_BUFFER_BIT);
                glClearColor(0, 0, 0, 1);
            }
            const int nstores = (int) (sizeof stores / sizeof *stores);
            GLint saved[sizeof stores / sizeof *stores];
            for (int i = 0; i < nstores; ++i) {
                glGetIntegerv(stores[i], &saved[i]);
                glPixelStorei(stores[i], settings[i]);
            }
            if (full)
                glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 12, 10, 5, 2, 0);
            else
                glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 12, 10, 5, 2);
            for (int i = 0; i < nstores; ++i) {
                GLint actual;
                glGetIntegerv(stores[i], &actual);
                CHECK(actual == settings[i],
                      "texture copy changed pixel store");
                glPixelStorei(stores[i], saved[i]);
            }
            glClear(GL_COLOR_BUFFER_BIT);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glReadPixels(16, 12, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
            CHECK(glGetError() == GL_NO_ERROR, "texture copy failed");
            CHECK(pixel[full] > 200 && pixel[1 - full] < 20 && pixel[2] < 20,
                  "texture copy used client row layout");
        }

        /* Only the LIBGL_TEXCOPY shadow keeps texels for glGetTexImage: the FBO
         * readback fallback reads zeros on the surfaceless Mesa runner.
         */
        const char *texcopy = getenv("LIBGL_TEXCOPY");
        if (texcopy && !strcmp(texcopy, "1")) {
            const GLuint rows[12] = {4, 4, 3, 4, 4, 6, 7, 7, 9, 7, 7, 12};
            const GLuint patch[3] = {10, 0, 11};
            GLuint result[16] = {0};
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 3, 4, 0, GL_RGBA,
                         GL_UNSIGNED_BYTE, rows);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 8);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 2, 1, 1, 2, GL_RGBA,
                            GL_UNSIGNED_BYTE, patch);
            glPixelStorei(GL_PACK_ALIGNMENT, 8);
            glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, result);
            CHECK(glGetError() == GL_NO_ERROR && result[3] == 0 &&
                      result[4] == 4 && result[6] == 10 && result[8] == 7 &&
                      result[10] == 11,
                  "texture shadow changed layout with pixel alignment");
            GLuint mip[4] = {0};
            glGetTexImage(GL_TEXTURE_2D, 1, GL_RGBA, GL_UNSIGNED_BYTE, mip);
            CHECK(glGetError() == GL_NO_ERROR && mip[0] == 4 && mip[1] == 0 &&
                      mip[2] == 7,
                  "mipmap readback ignored pack alignment");
            glPixelStorei(GL_PACK_ALIGNMENT, 4);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        }

        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA,
                     GL_UNSIGNED_BYTE, texel);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE);
        glColor4f(0.5f, 1, 1, 1);
        glTexCoord2f(0.5f, 0.5f);
        glClear(GL_COLOR_BUFFER_BIT);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glFinish();
        glReadPixels(16, 12, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
        CHECK(pixel[0] >= 62 && pixel[0] <= 66 && pixel[1] > 200 &&
                  pixel[2] > 200,
              "default texture combine did not modulate the texture and color");
        CHECK(glGetError() == GL_NO_ERROR,
              "GL error during default texture combine");
        glDisable(GL_TEXTURE_2D);
        glDeleteTextures(1, &texture);
        glDisableClientState(GL_VERTEX_ARRAY);
        bindBuffer(GL_ARRAY_BUFFER, 0);
        deleteBuffers(1, &vbo);
    }

    glViewport(0, 0, 32, 32);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glFrustum(-1, 1, -1, 1, 1, 10);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glClear(GL_COLOR_BUFFER_BIT);
    glColor4f(1, 1, 1, 1);
    glRasterPos3f(1, 0, -2);
    values[0] = -1;
    glGetIntegerv(GL_CURRENT_RASTER_POSITION_VALID, values);
    CHECK(values[0] == GL_TRUE && glGetError() == GL_NO_ERROR,
          "perspective raster position should be valid");
    glBitmap(8, 8, 0, 0, 0, 0, bitmap);
    glFinish();
    glReadPixels(25, 17, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    CHECK(pixel[0] > 200 && pixel[1] > 200 && pixel[2] > 200,
          "perspective raster position did not divide by clip w");
    while (glGetError() != GL_NO_ERROR) {
    }
    glClear(GL_COLOR_BUFFER_BIT);
    glRasterPos3f(0, 0, -2);
    glRasterPos3f(0, 0, 1); /* Behind the camera. */
    values[0] = -1;
    glGetIntegerv(GL_CURRENT_RASTER_POSITION_VALID, values);
    GLboolean valid = GL_TRUE;
    glGetBooleanv(GL_CURRENT_RASTER_POSITION_VALID, &valid);
    CHECK(values[0] == GL_FALSE && valid == GL_FALSE &&
              glGetError() == GL_NO_ERROR,
          "clipped raster position should be invalid");
    glBitmap(8, 8, 0, 0, 0, 0, bitmap);
    const GLubyte white[] = {255, 255, 255, 255};
    glDrawPixels(1, 1, GL_RGBA, GL_UNSIGNED_BYTE, white);
    glFinish();
    glReadPixels(17, 17, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    CHECK(!pixel[0] && !pixel[1] && !pixel[2],
          "pixels drew at a previously valid but now clipped raster position");
    void (*windowPos3f)(GLfloat, GLfloat, GLfloat) =
        dlsym(RTLD_DEFAULT, "glWindowPos3f");
    CHECK(windowPos3f != NULL, "window-position entry point unavailable");
    if (windowPos3f) {
        glViewport(0, 0, 32, 32);
        glClear(GL_COLOR_BUFFER_BIT);
        windowPos3f(10, 10, 0);
        glDrawPixels(1, 1, GL_RGBA, GL_UNSIGNED_BYTE, white);
        glFinish();
        glReadPixels(10, 10, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
        CHECK(pixel[0] > 200 && pixel[1] > 200 && pixel[2] > 200,
              "valid glDrawPixels failed on GLES 2");
        CHECK(glGetError() == GL_NO_ERROR,
              "valid glDrawPixels generated a GL error");
        glViewport(0, 0, 32, 32);
        glClear(GL_COLOR_BUFFER_BIT);
        windowPos3f(8, 9, 0);
        glViewport(4, 5, 16, 16);
        glPushAttrib(GL_CURRENT_BIT);
        glRasterPos3f(0, 0, 1); /* Invalid under the perspective projection. */
        glPopAttrib();
        glGetBooleanv(GL_CURRENT_RASTER_POSITION_VALID, &valid);
        CHECK(valid == GL_TRUE,
              "GL_CURRENT_BIT did not restore raster validity");
        glBitmap(8, 8, 0, 0, 0, 0, bitmap);
        glFinish();
        glReadPixels(9, 10, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
        CHECK(pixel[0] > 200 && pixel[1] > 200 && pixel[2] > 200,
              "viewport or attribute stack moved the current raster position");
        glClear(GL_COLOR_BUFFER_BIT);
        glViewport(4, 5, 16, 16);
        windowPos3f(4, 5, -1);
        glGetBooleanv(GL_CURRENT_RASTER_POSITION_VALID, &valid);
        CHECK(valid == GL_TRUE && glGetError() == GL_NO_ERROR,
              "window position did not restore raster validity");
        glBitmap(8, 8, 0, 0, 0, 0, bitmap);
        glFinish();
        glReadPixels(5, 6, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
        CHECK(pixel[0] > 200 && pixel[1] > 200 && pixel[2] > 200,
              "window-position bitmap ignored the viewport origin");
        glViewport(0, 0, 32, 32);
        glClear(GL_COLOR_BUFFER_BIT);
        windowPos3f(-4, 0, 0);
        glGetBooleanv(GL_CURRENT_RASTER_POSITION_VALID, &valid);
        CHECK(valid == GL_TRUE, "negative window position became invalid");
        glBitmap(8, 8, 0, 0, 0, 0, bitmap);
        glFinish();
        glReadPixels(1, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
        CHECK(pixel[0] > 200 && pixel[1] > 200 && pixel[2] > 200,
              "negative window-position bitmap was not clipped into view");
        glReadPixels(5, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
        CHECK(!pixel[0] && !pixel[1] && !pixel[2],
              "negative window-position bitmap exceeded its visible width");

        GLuint list = glGenLists(1);
        CHECK(list != 0, "could not create bitmap display list");
        glNewList(list, GL_COMPILE);
        glBitmap(8, 8, 0, 0, 7, 0, NULL);
        glEndList();
        CHECK(glGetError() == GL_NO_ERROR,
              "NULL bitmap display-list compilation failed");
        glClear(GL_COLOR_BUFFER_BIT);
        windowPos3f(0, 0, 0);
        glCallList(list);
        glBitmap(8, 8, 0, 0, 0, 0, bitmap);
        glFinish();
        glReadPixels(8, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
        CHECK(pixel[0] > 200 && pixel[1] > 200 && pixel[2] > 200,
              "NULL bitmap in display list did not advance raster position");
        glDeleteLists(list, 1);
    }

    glXMakeCurrent(dpy, None, NULL);
    glXDestroyPbuffer(dpy, surface);
    glXDestroyContext(dpy, ctx);
    XFree(configs);
    XCloseDisplay(dpy);
    if (!failures)
        puts("test-gl4es-upstream: ok");
    return failures != 0;
}
