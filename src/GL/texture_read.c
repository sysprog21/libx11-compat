#include "texture.h"

#include "hardext.h"
#include "streaming.h"
#include "array.h"
#include "blit.h"
#include "decompress.h"
#include "debug.h"
#include "enum_info.h"
#include "fpe.h"
#include "framebuffers.h"
#include "gles.h"
#include "init.h"
#include "loader.h"
#include "matrix.h"
#include "pixel.h"
#include "raster.h"

// #define DEBUG
#define DBG(a)

static int inline nlevel(int size, int level)
{
    if (size) {
        size >>= level;
        if (!size)
            size = 1;
    }
    return size;
}

// Scratch buffer for a width x height image of format/type with every row
// padded to 8 bytes, the largest pack or unpack alignment, so it holds the
// image whatever alignment the GLES read or upload applies to it. One spare
// byte keeps an empty image from asking malloc for zero bytes. zeroed clears
// it.
static void *alloc_scratch(GLsizei width,
                           GLsizei height,
                           GLenum format,
                           GLenum type,
                           int zeroed)
{
    const size_t pixel = pixel_sizeof(format, type);
    if (width < 0 || height < 0 ||
        (pixel && (size_t) width > (SIZE_MAX - 8) / pixel))
        return NULL;
    const size_t row = widthalign((size_t) width * pixel, 8);
    if (height && row > (SIZE_MAX - 1) / (size_t) height)
        return NULL;
    return zeroed ? calloc(1, row * height + 1) : malloc(row * height + 1);
}

typedef struct {
    GLuint pack_align, unpack_align;
    GLuint pack_row_length, pack_skip_pixels, pack_skip_rows;
    GLuint unpack_row_length, unpack_skip_pixels, unpack_skip_rows;
} copy_layout_t;

static void set_copy_layout(copy_layout_t layout)
{
    texture_state_t *t = &glstate->texture;
    // Only alignment reaches GLES. Avoid clearing shim errors on restore.
    LOAD_GLES(glPixelStorei);
    if (t->pack_align != layout.pack_align)
        gles_glPixelStorei(GL_PACK_ALIGNMENT, layout.pack_align);
    if (t->unpack_align != layout.unpack_align)
        gles_glPixelStorei(GL_UNPACK_ALIGNMENT, layout.unpack_align);
    t->pack_align = layout.pack_align;
    t->unpack_align = layout.unpack_align;
    t->pack_row_length = layout.pack_row_length;
    t->pack_skip_pixels = layout.pack_skip_pixels;
    t->pack_skip_rows = layout.pack_skip_rows;
    t->unpack_row_length = layout.unpack_row_length;
    t->unpack_skip_pixels = layout.unpack_skip_pixels;
    t->unpack_skip_rows = layout.unpack_skip_rows;
}

static copy_layout_t begin_copy_layout(void)
{
    const texture_state_t *t = &glstate->texture;
    copy_layout_t saved = {
        t->pack_align,         t->unpack_align,     t->pack_row_length,
        t->pack_skip_pixels,   t->pack_skip_rows,   t->unpack_row_length,
        t->unpack_skip_pixels, t->unpack_skip_rows,
    };
    set_copy_layout((copy_layout_t) {.pack_align = 1, .unpack_align = 1});
    return saved;
}

void APIENTRY_GL4ES gl4es_glCopyTexImage2D(GLenum target,
                                           GLint level,
                                           GLenum internalformat,
                                           GLint x,
                                           GLint y,
                                           GLsizei width,
                                           GLsizei height,
                                           GLint border)
{
    DBG(printf("glCopyTexImage2D(%s, %i, %s, %i, %i, %i, %i, %i), "
               "glstate->fbo.current_fb=%p\n",
               PrintEnum(target), level, PrintEnum(internalformat), x, y, width,
               height, border, glstate->fbo.current_fb);)
    // PUSH_IF_COMPILING(glCopyTexImage2D);
    FLUSH_BEGINEND;
    const GLuint itarget = what_target(target);

    // actually bound if targeting shared TEX2D
    realize_bound(glstate->texture.active, target);

    if (width < 0 || height < 0 || level < 0) {
        errorShim(GL_INVALID_VALUE);
        return;
    }
    if (globals4es.skiptexcopies) {
        DBG(printf("glCopyTexImage2D skipped.\n"));
        return;
    }

    errorGL();

    // "Unmap" if buffer mapped...
    glbuffer_t *pack = glstate->vao->pack;
    glbuffer_t *unpack = glstate->vao->unpack;
    glstate->vao->pack = NULL;
    glstate->vao->unpack = NULL;

    readfboBegin();  // multiple readfboBegin() can be chained...
    gltexture_t *bound =
        glstate->texture.bound[glstate->texture.active][itarget];

    if (glstate->fbo.current_fb->read_type == 0) {
        LOAD_GLES(glGetIntegerv);
        gles_glGetIntegerv(GL_IMPLEMENTATION_COLOR_READ_FORMAT_OES,
                           (GLint *) &glstate->fbo.current_fb->read_format);
        gles_glGetIntegerv(GL_IMPLEMENTATION_COLOR_READ_TYPE_OES,
                           (GLint *) &glstate->fbo.current_fb->read_type);
    }
    int copytex =
        ((bound->format == GL_RGBA && bound->type == GL_UNSIGNED_BYTE) ||
         (bound->format == glstate->fbo.current_fb->read_format &&
          bound->type == glstate->fbo.current_fb->read_type));

    if (copytex) {
        GLenum fmt;
        switch (internalformat) {
        case GL_ALPHA:
        case GL_ALPHA8:
            fmt = GL_ALPHA;
            break;
        case GL_LUMINANCE:
        case GL_LUMINANCE8:
            fmt = GL_LUMINANCE;
            break;
        case GL_LUMINANCE_ALPHA:
        case GL_LUMINANCE8_ALPHA8:
            fmt = GL_LUMINANCE_ALPHA;
            break;
        case GL_RGB:
        case 3:
            fmt = GL_RGB;
            break;
        default:
            fmt = GL_RGBA;
        }
        LOAD_GLES(glCopyTexImage2D);
        gles_glCopyTexImage2D(target, level, fmt, x, y, width, height, border);
        if (level == 0)
            texture_drop_shadow(bound);
    } else {
        void *tmp = alloc_scratch(width, height, GL_RGBA, GL_UNSIGNED_BYTE, 0);
        if (tmp) {
            copy_layout_t saved = begin_copy_layout();
            gl4es_glReadPixels(x, y, width, height, GL_RGBA, GL_UNSIGNED_BYTE,
                               tmp);
            gl4es_glTexImage2D(target, level, internalformat, width, height,
                               border, GL_RGBA, GL_UNSIGNED_BYTE, tmp);
            set_copy_layout(saved);
            free(tmp);
        } else
            errorShim(GL_OUT_OF_MEMORY);
    }
    readfboEnd();
    // "Remap" if buffer mapped...
    glstate->vao->pack = pack;
    glstate->vao->unpack = unpack;
}

void APIENTRY_GL4ES gl4es_glCopyTexSubImage2D(GLenum target,
                                              GLint level,
                                              GLint xoffset,
                                              GLint yoffset,
                                              GLint x,
                                              GLint y,
                                              GLsizei width,
                                              GLsizei height)
{
    const GLuint itarget = what_target(target);

    // WARNING: It seems glColorMask has an impact on what channel are actually
    // copied by this. The crude glReadPixel / glTexSubImage cannot emulate
    // that, and proper emulation will take need 2 read pixels. And using the
    // real glCopyTexSubImage2D needs that the FrameBuffer were data are read is
    // compatible with the Texture it's copied to...
    DBG(printf(
            "glCopyTexSubImage2D(%s, %i, %i, %i, %i, %i, %i, %i), bounded "
            "texture=%u format/type=%s, %s\n",
            PrintEnum(target), level, xoffset, yoffset, x, y, width, height,
            (glstate->texture.bound[glstate->texture.active][itarget])
                ? glstate->texture.bound[glstate->texture.active][itarget]
                      ->texture
                : 0,
            PrintEnum(
                (glstate->texture.bound[glstate->texture.active][itarget])
                    ? glstate->texture.bound[glstate->texture.active][itarget]
                          ->format
                    : 0),
            PrintEnum(
                (glstate->texture.bound[glstate->texture.active][itarget])
                    ? glstate->texture.bound[glstate->texture.active][itarget]
                          ->type
                    : 0));)
    // PUSH_IF_COMPILING(glCopyTexSubImage2D);
    FLUSH_BEGINEND;

    if (width < 0 || height < 0 || level < 0) {
        errorShim(GL_INVALID_VALUE);
        return;
    }
    if (globals4es.skiptexcopies) {
        DBG(printf("glCopyTexSubImage2D skipped.\n"));
        return;
    }

    LOAD_GLES(glCopyTexSubImage2D);
    errorGL();
    realize_bound(glstate->texture.active, target);

    // "Unmap" if buffer mapped...
    glbuffer_t *pack = glstate->vao->pack;
    glbuffer_t *unpack = glstate->vao->unpack;
    glstate->vao->pack = NULL;
    glstate->vao->unpack = NULL;

    readfboBegin();  // multiple readfboBegin() can be chained...

    gltexture_t *bound =
        glstate->texture.bound[glstate->texture.active][itarget];
    {
        int copytex = 0;
        if (glstate->fbo.current_fb->read_type == 0) {
            LOAD_GLES(glGetIntegerv);
            gles_glGetIntegerv(GL_IMPLEMENTATION_COLOR_READ_FORMAT_OES,
                               (GLint *) &glstate->fbo.current_fb->read_format);
            gles_glGetIntegerv(GL_IMPLEMENTATION_COLOR_READ_TYPE_OES,
                               (GLint *) &glstate->fbo.current_fb->read_type);
        }
        copytex =
            ((bound->format == GL_RGBA && bound->type == GL_UNSIGNED_BYTE) ||
             (bound->format == glstate->fbo.current_fb->read_format &&
              bound->type == glstate->fbo.current_fb->read_type));
        if (copytex || !glstate->colormask[0] || !glstate->colormask[1] ||
            !glstate->colormask[2] || !glstate->colormask[3]) {
            gles_glCopyTexSubImage2D(target, level, xoffset, yoffset, x, y,
                                     width, height);
            if (level == 0)
                texture_drop_shadow(bound);
            if (((((bound->max_level == level) &&
                   (level || bound->mipmap_need)) &&
                  (globals4es.automipmap != 3) && (bound->mipmap_need != 0))) &&
                !(bound->max_level == bound->base_level &&
                  bound->base_level == 0)) {
                LOAD_GLES2_OR_OES(glGenerateMipmap);
                if (gles_glGenerateMipmap)
                    gles_glGenerateMipmap(to_target(itarget));
            }
        } else {
            GLenum format = bound->format;
            GLenum type = bound->type;

            // Zeroed: a readback whose conversion fails uploads black, not
            // stale heap.
            void *tmp = alloc_scratch(width, height, format, type, 1);
            if (tmp) {
                copy_layout_t saved = begin_copy_layout();
                gl4es_glReadPixels(x, y, width, height, format, type, tmp);
                // mipmap will be calculated buy gl4es_glTexSubImage2D
                gl4es_glTexSubImage2D(target, level, xoffset, yoffset, width,
                                      height, format, type, tmp);
                set_copy_layout(saved);
                free(tmp);
            } else
                errorShim(GL_OUT_OF_MEMORY);
        }
    }
    readfboEnd();
    // "Remap" if buffer mapped...
    glstate->vao->pack = pack;
    glstate->vao->unpack = unpack;
}

void APIENTRY_GL4ES gl4es_glReadPixels(GLint x,
                                       GLint y,
                                       GLsizei width,
                                       GLsizei height,
                                       GLenum format,
                                       GLenum type,
                                       GLvoid *data)
{
    DBG(printf("glReadPixels(%i, %i, %i, %i, %s, %s, 0x%p)\n", x, y, width,
               height, PrintEnum(format), PrintEnum(type), data);)
    FLUSH_BEGINEND;
    if (glstate->list.compiling && glstate->list.active) {
        errorShim(GL_INVALID_OPERATION);
        return;  // never in list
    }
    if (width < 0 || height < 0) {
        errorShim(GL_INVALID_VALUE);
        return;
    }
    LOAD_GLES(glReadPixels);
    errorGL();
    GLvoid *dst = data;
    if (glstate->vao->pack)
        dst = (char *) dst + (uintptr_t) glstate->vao->pack->data;

    readfboBegin();
    if ((format == GL_RGBA &&
         type == GL_UNSIGNED_BYTE)  // should not use default GL_RGBA on Pandora
                                    // as it's very slow...
        || (format == glstate->readf &&
            type == glstate->readt)  // use the IMPLEMENTATION_READ too...
        || (format == GL_DEPTH_COMPONENT &&
            (type == GL_FLOAT ||
             type == GL_HALF_FLOAT)))  // this one will probably fail, as DEPTH
                                       // is not readable on most GLES hardware
    {
        // easy passthru
        gles_glReadPixels(x, y, width, height, format, type, dst);
        readfboEnd();
        return;
    }
    // grab data in GL_RGBA format
    int use_bgra = 0;
    if (glstate->readf == GL_BGRA && glstate->readt == GL_UNSIGNED_BYTE)
        use_bgra = 1;  // if IMPLEMENTATION_READ is BGRA, then use it as it's
                       // probably faster then RGBA.
    GLvoid *pixels = alloc_scratch(width, height, GL_RGBA, GL_UNSIGNED_BYTE, 0);
    if (!pixels) {
        readfboEnd();
        errorShim(GL_OUT_OF_MEMORY);
        return;
    }
    gles_glReadPixels(x, y, width, height, use_bgra ? GL_BGRA : GL_RGBA,
                      GL_UNSIGNED_BYTE, pixels);
    if (!pixel_convert(pixels, &dst, width, height,
                       use_bgra ? GL_BGRA : GL_RGBA, GL_UNSIGNED_BYTE, format,
                       type, 0, glstate->texture.pack_align)) {
        LOGE("ReadPixels error: (%s, UNSIGNED_BYTE -> %s, %s )\n",
             PrintEnum(use_bgra ? GL_BGRA : GL_RGBA), PrintEnum(format),
             PrintEnum(type));
    }
    free(pixels);
    readfboEnd();
    return;
}


void APIENTRY_GL4ES gl4es_glGetTexImage(GLenum target,
                                        GLint level,
                                        GLenum format,
                                        GLenum type,
                                        GLvoid *img)
{
    DBG(printf("glGetTexImage(%s, %i, %s, %s, %p)\n", PrintEnum(target), level,
               PrintEnum(format), PrintEnum(type), img);)
    FLUSH_BEGINEND;
    const GLuint itarget = what_target(target);

    realize_bound(glstate->texture.active, target);

    gltexture_t *bound =
        glstate->texture.bound[glstate->texture.active][itarget];
    int width = bound->width;
    int height = bound->height;
    int nwidth = bound->nwidth;
    int nheight = bound->nheight;
    int shrink = bound->shrink;
    if (level != 0) {
        // Level 0 reads back tightly packed and into client memory whatever
        // pack buffer the application has bound. The framebuffer readback
        // returns the unshrunk size; the texcopydata shadow holds the shrunk
        // texture, so only the former is scaled back up. Zeroed so a level 0
        // that writes nothing yields black rather than stale heap.
        if (!(globals4es.texcopydata && texture_shadow_current(bound))) {
            width <<= shrink;
            height <<= shrink;
        }
        void *tmp = alloc_scratch(width, height, format, type, 1);
        if (!tmp) {
            errorShim(GL_OUT_OF_MEMORY);
            return;
        }
        void *tmp2;
        glbuffer_t *pack = glstate->vao->pack;
        glstate->vao->pack = NULL;
        copy_layout_t saved = begin_copy_layout();
        gl4es_glGetTexImage(map_tex_target(target), 0, format, type, tmp);
        set_copy_layout(saved);
        glstate->vao->pack = pack;
        if (pack)
            img = (char *) img + (uintptr_t) pack->data;
        for (int i = 0; i < level; i++) {
            tmp2 = NULL;
            pixel_halfscale(tmp, &tmp2, width, height, format, type);
            free(tmp);
            tmp = tmp2;
            if (!tmp) {
                errorShim(GL_OUT_OF_MEMORY);
                return;
            }
            width = nlevel(width, 1);
            height = nlevel(height, 1);
        }
        if (!pixel_convert_aligned(tmp, &img, width, height, format, type,
                                   format, type, 0, 1,
                                   glstate->texture.pack_align))
            errorShim(GL_OUT_OF_MEMORY);
        free(tmp);
        return;
    }

    if (target != GL_TEXTURE_2D) {
        return;
    }

    DBG(printf(
            "glGetTexImage(%s, %i, %s, %s, 0x%p), texture=0x%x, size=%i,%i\n",
            PrintEnum(target), level, PrintEnum(format), PrintEnum(type), img,
            bound->glname, width, height);)

    GLvoid *dst = img;
    if (glstate->vao->pack)
        dst = (char *) dst + (uintptr_t) glstate->vao->pack->data;
    if (globals4es.texcopydata && texture_shadow_current(bound)) {
        noerrorShim();
        if (!pixel_convert_aligned(bound->data, &dst, width, height, GL_RGBA,
                                   GL_UNSIGNED_BYTE, format, type, 0, 1,
                                   glstate->texture.pack_align))
            printf("LIBGL: Error on pixel_convert while glGetTexImage\n");
    } else {
        // Setup an FBO the same size of the texture
        GLuint oldBind = bound->glname;
        GLuint old_fbo = glstate->fbo.current_fb->id;
        GLuint fbo;

        // if the texture is not RGBA or RGB or ALPHA, the "just attach texture
        // to the fbo" trick will not work, and a full Blit has to be done
        if ((bound->format == GL_RGBA || bound->format == GL_RGB ||
             (bound->format == GL_BGRA && hardext.bgra8888) ||
             bound->format == GL_ALPHA) &&
            (shrink == 0)) {
            gl4es_glGenFramebuffers(1, &fbo);
            gl4es_glBindFramebuffer(GL_FRAMEBUFFER_OES, fbo);
            gl4es_glFramebufferTexture2D(GL_FRAMEBUFFER_OES,
                                         GL_COLOR_ATTACHMENT0_OES,
                                         GL_TEXTURE_2D, oldBind, 0);
            // Read the pixels!
            gl4es_glReadPixels(
                0, nheight - height, width, height, format, type,
                img);  // using "full" version with conversion of format/type
            gl4es_glBindFramebuffer(GL_FRAMEBUFFER_OES, old_fbo);
            gl4es_glDeleteFramebuffers(1, &fbo);
            noerrorShim();
        } else {
            gl4es_glGenFramebuffers(1, &fbo);
            gl4es_glBindFramebuffer(GL_FRAMEBUFFER_OES, fbo);
            GLuint temptex;
            gl4es_glGenTextures(1, &temptex);
            gl4es_glBindTexture(GL_TEXTURE_2D, temptex);
            gl4es_glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, nwidth << shrink,
                               nheight << shrink, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                               0);
            gl4es_glFramebufferTexture2D(GL_FRAMEBUFFER_OES,
                                         GL_COLOR_ATTACHMENT0_OES,
                                         GL_TEXTURE_2D, temptex, 0);
            gl4es_glBindTexture(GL_TEXTURE_2D, oldBind);
            // blit the texture
            gl4es_glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
            gl4es_glClear(GL_COLOR_BUFFER_BIT);
            gl4es_blitTexture(oldBind, 0.f, 0.f, width, height, nwidth, nheight,
                              1.0f, 1.0f, nwidth << shrink, nheight << shrink,
                              0, 0, BLIT_OPAQUE);
            // Read the pixels!
            gl4es_glReadPixels(
                0, (nheight - height) << shrink, width << shrink,
                height << shrink, format, type,
                img);  // using "full" version with conversion of format/type
            gl4es_glBindFramebuffer(GL_FRAMEBUFFER_OES, old_fbo);
            gl4es_glDeleteFramebuffers(1, &fbo);
            gl4es_glDeleteTextures(1, &temptex);
            noerrorShim();
        }
    }
}

void APIENTRY_GL4ES gl4es_glCopyTexImage1D(GLenum target,
                                           GLint level,
                                           GLenum internalformat,
                                           GLint x,
                                           GLint y,
                                           GLsizei width,
                                           GLint border)
{
    gl4es_glCopyTexImage2D(GL_TEXTURE_1D, level, internalformat, x, y, width, 1,
                           border);
}

void APIENTRY_GL4ES gl4es_glCopyTexSubImage1D(GLenum target,
                                              GLint level,
                                              GLint xoffset,
                                              GLint x,
                                              GLint y,
                                              GLsizei width)
{
    gl4es_glCopyTexSubImage2D(GL_TEXTURE_1D, level, xoffset, 0, x, y, width, 1);
}

// Direct wrapper
AliasExport(
    void,
    glGetTexImage,
    ,
    (GLenum target, GLint level, GLenum format, GLenum type, GLvoid *img));
AliasExport(void,
            glReadPixels,
            ,
            (GLint x,
             GLint y,
             GLsizei width,
             GLsizei height,
             GLenum format,
             GLenum type,
             GLvoid *data));
AliasExport(void,
            glCopyTexImage1D,
            ,
            (GLenum target,
             GLint level,
             GLenum internalformat,
             GLint x,
             GLint y,
             GLsizei width,
             GLint border));
AliasExport(void,
            glCopyTexImage2D,
            ,
            (GLenum target,
             GLint level,
             GLenum internalformat,
             GLint x,
             GLint y,
             GLsizei width,
             GLsizei height,
             GLint border));
AliasExport(void,
            glCopyTexSubImage2D,
            ,
            (GLenum target,
             GLint level,
             GLint xoffset,
             GLint yoffset,
             GLint x,
             GLint y,
             GLsizei width,
             GLsizei height));
AliasExport(void,
            glCopyTexSubImage1D,
            ,
            (GLenum target,
             GLint level,
             GLint xoffset,
             GLint x,
             GLint y,
             GLsizei width));
