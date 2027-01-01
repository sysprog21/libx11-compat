# Direct desktop-GL path (no gl4es): tests/test-glx-direct links libx11-compat
# for Xlib + glX* and GLVND's gl-only libOpenGL for gl*, so its calls dispatch
# straight to the system Mesa desktop context src/glx.c creates on EGL. Linking
# libOpenGL rather than libGL.so matters: libGL also exports glX* (via libGLX),
# which would shadow ours and send the client to a real X server. The check
# asserts the binary carries neither libGL.so.1 nor libGLX, runs the GL 1.x
# self-checks (GL_SELECT, GL_FEEDBACK, display lists, attrib stack), then takes
# a headless snapshot and asserts it paints. Linux + GLX=1 + Mesa only; a no-op
# elsewhere, so it is safe inside check-glx.

GLX_DIRECT_BIN := $(OUT)/tests/test-glx-direct
GLX_PIXMAP_GL4ES_BIN := $(OUT)/tests/test-glx-pixmap-gl4es
GLX_PIXMAP_GLES_BIN := $(OUT)/tests/test-glx-pixmap-gles
GL4ES_UPSTREAM_BIN := $(OUT)/tests/test-gl4es-upstream

# A skipped check (missing EGL/GLES libraries, no X display) exits 0 so a plain
# `make check` works anywhere; set REQUIRE_GLX_DIRECT=1 (e.g. in CI) to make
# every skip on Linux with GLX=1 a failure instead of a silent loss of coverage.
# The unsupported-platform fallback below always skips.
GLX_DIRECT_SKIP_RC := $(if $(filter 1,$(REQUIRE_GLX_DIRECT)),1,0)

# Shell fragment: run under the current X display, else under xvfb-run, else
# skip the whole recipe instead of failing with "command not found".
GLX_DIRECT_RUNNER = runner=; if [ -z "$${DISPLAY:-}" ]; then \
	    command -v xvfb-run >/dev/null || { echo "  SKIP    (no DISPLAY and no xvfb-run)"; exit $(GLX_DIRECT_SKIP_RC); }; \
	    runner="xvfb-run -a"; fi;

.PHONY: check-glx-direct

ifeq ($(GLX)/$(UNAME_S),1/Linux)
$(GLX_DIRECT_BIN): tests/test-glx-direct.c src/glx-pixel.h $(TARGET) $(UPSTREAM_HEADERS_STAMP) \
    $(GL_HDR_CACHE)/GL/gl.h $(GL_HDR_CACHE)/GL/glext.h
	@mkdir -p $(dir $@)
	@echo "  CC      $<"
	$(Q)$(CC) $(CPPFLAGS) $(FP_CFLAGS) $(CFLAGS_EXTRA) -I$(GL_HDR_CACHE) $< \
	    $(TARGET) -lOpenGL $(TEST_LDFLAGS) -o $@

$(GLX_PIXMAP_GL4ES_BIN): tests/test-glx-pixmap-gl4es.c $(TARGET) \
    $(OUT)/gl4es/libGL.so $(UPSTREAM_HEADERS_STAMP) $(GL_HDR_CACHE)/GL/gl.h
	@mkdir -p $(dir $@)
	@echo "  CC      $<"
	$(Q)$(CC) $(CPPFLAGS) $(FP_CFLAGS) $(CFLAGS_EXTRA) -I$(GL_HDR_CACHE) $< \
	    $(TARGET) -L$(OUT)/gl4es -lGL $(TEST_LDFLAGS) -o $@

$(GLX_PIXMAP_GLES_BIN): tests/test-glx-pixmap-gl4es.c $(TARGET) \
    $(UPSTREAM_HEADERS_STAMP) $(GL_HDR_CACHE)/GL/gl.h
	@mkdir -p $(dir $@)
	@echo "  CC      $< (GLES)"
	$(Q)$(CC) $(CPPFLAGS) $(FP_CFLAGS) $(CFLAGS_EXTRA) -I$(GL_HDR_CACHE) $< \
	    $(TARGET) -lGLESv2 $(TEST_LDFLAGS) -o $@

$(GL4ES_UPSTREAM_BIN): tests/test-gl4es-upstream.c $(TARGET) \
    $(OUT)/gl4es/libGL.so $(UPSTREAM_HEADERS_STAMP) $(GL_HDR_CACHE)/GL/gl.h
	@mkdir -p $(dir $@)
	@echo "  CC      $<"
	$(Q)$(CC) $(CPPFLAGS) $(FP_CFLAGS) $(CFLAGS_EXTRA) -I$(GL_HDR_CACHE) $< \
	    $(TARGET) -L$(OUT)/gl4es -lGL -ldl $(TEST_LDFLAGS) -o $@

## Render through the direct desktop-GL path (libOpenGL + system Mesa, no gl4es)
check-glx-direct:
	$(Q)egl=$$($(CC) -print-file-name=libEGL.so.1); \
	    ogl=$$($(CC) -print-file-name=libOpenGL.so); \
	    if [ ! -f "$$egl" ] || [ ! -f "$$ogl" ]; then \
	        echo "  SKIP    glx-direct (no system libEGL.so.1/libOpenGL.so; install libegl-dev libopengl-dev)"; \
	        exit $(GLX_DIRECT_SKIP_RC); \
	    fi; \
	    set -e; \
	    $(MAKE) --no-print-directory $(GLX_DIRECT_BIN); \
	    echo "  CHECK   glx-direct links libOpenGL only"; \
	    needed=$$(readelf -d $(GLX_DIRECT_BIN) | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p'); \
	    echo "$$needed" | grep -qx 'libOpenGL.so.0' || \
	        { echo "  FAIL    glx-direct does not link libOpenGL.so.0" >&2; exit 1; }; \
	    if echo "$$needed" | grep -Eq '^lib(GL|GLX)\.so'; then \
	        echo "  FAIL    glx-direct links libGL/libGLX: $$needed" >&2; exit 1; \
	    fi; \
	    echo "  CHECK   glx-direct GL 1.x self-checks"; \
	    $(GLX_DIRECT_RUNNER) \
	    LD_LIBRARY_PATH=$(abspath $(OUT))$${LD_LIBRARY_PATH:+:$$LD_LIBRARY_PATH} \
	        LIBX11_COMPAT_EGL="$$egl" EGL_PLATFORM=surfaceless \
	        $$runner $(GLX_DIRECT_BIN) --once; \
	    for version in 2.1 1.4; do \
	        echo "  CHECK   glx-direct legacy GL $$version pixmap fallback"; \
	        LD_LIBRARY_PATH=$(abspath $(OUT))$${LD_LIBRARY_PATH:+:$$LD_LIBRARY_PATH} \
	            LIBX11_COMPAT_EGL="$$egl" EGL_PLATFORM=surfaceless \
	            MESA_GL_VERSION_OVERRIDE="$$version" MESA_GLES_VERSION_OVERRIDE=1.0 \
	            $$runner $(GLX_DIRECT_BIN) --once; \
	    done; \
	    echo "  CHECK   glx-direct render"; \
	    LIBX11_COMPAT_EGL="$$egl" EGL_PLATFORM=surfaceless \
	        scripts/glx-snapshot.sh $(GLX_DIRECT_BIN) $(OUT)/glx-direct.png; \
	    $(PYTHON) scripts/assert-image-content.py $(OUT)/glx-direct.png 0.05
	$(Q)egl=$$($(CC) -print-file-name=libEGL.so.1); \
	    gles=$$($(CC) -print-file-name=libGLESv2.so.2); \
	    if [ ! -f "$$egl" ] || [ ! -f "$$gles" ]; then \
	        echo "  SKIP    gl4es GLXPixmap (no system EGL/GLES runtime)"; exit $(GLX_DIRECT_SKIP_RC); fi; \
	    set -e; $(MAKE) --no-print-directory $(GLX_PIXMAP_GL4ES_BIN); \
	    $(GLX_DIRECT_RUNNER) \
	    echo "  CHECK   gl4es GLXPixmap X-to-GL synchronization"; \
	    LD_LIBRARY_PATH=$(abspath $(OUT)):$(abspath $(OUT)/gl4es)$${LD_LIBRARY_PATH:+:$$LD_LIBRARY_PATH} \
	        LIBX11_COMPAT_EGL="$$egl" EGL_PLATFORM=surfaceless MESA_GLES_VERSION_OVERRIDE=2.0 \
	        $$runner $(GLX_PIXMAP_GL4ES_BIN)
	$(Q)egl=$$($(CC) -print-file-name=libEGL.so.1); \
	    gles=$$($(CC) -print-file-name=libGLESv2.so); \
	    if [ ! -f "$$egl" ] || [ ! -f "$$gles" ]; then \
	        echo "  SKIP    GLES GLXPixmap (no EGL/GLES development libraries)"; exit $(GLX_DIRECT_SKIP_RC); fi; \
	    set -e; $(MAKE) --no-print-directory $(GLX_PIXMAP_GLES_BIN); \
	    $(GLX_DIRECT_RUNNER) \
	    echo "  CHECK   GLES GLXPixmap synchronization"; \
	    LD_LIBRARY_PATH=$(abspath $(OUT))$${LD_LIBRARY_PATH:+:$$LD_LIBRARY_PATH} \
	        LIBX11_COMPAT_EGL="$$egl" EGL_PLATFORM=surfaceless MESA_GLES_VERSION_OVERRIDE=2.0 \
	        $$runner $(GLX_PIXMAP_GLES_BIN)
	$(Q)egl=$$($(CC) -print-file-name=libEGL.so.1); \
	    gles=$$($(CC) -print-file-name=libGLESv2.so.2); \
	    if [ ! -f "$$egl" ] || [ ! -f "$$gles" ]; then \
	        echo "  SKIP    gl4es regressions (no system EGL/GLES runtime)"; exit $(GLX_DIRECT_SKIP_RC); fi; \
	    set -e; $(MAKE) --no-print-directory $(GL4ES_UPSTREAM_BIN); \
	    $(GLX_DIRECT_RUNNER) \
	    echo "  CHECK   gl4es translator regressions"; \
	    for copy in 0 1; do \
	        LD_LIBRARY_PATH=$(abspath $(OUT)):$(abspath $(OUT)/gl4es)$${LD_LIBRARY_PATH:+:$$LD_LIBRARY_PATH} \
	            LIBX11_COMPAT_EGL="$$egl" EGL_PLATFORM=surfaceless \
	            LIBGL_NOTEST=1 MESA_GLES_VERSION_OVERRIDE=2.0 \
	            LIBGL_TEXCOPY=$$copy $$runner $(GL4ES_UPSTREAM_BIN); \
	    done
else
check-glx-direct:
	@echo "  SKIP    glx-direct (needs Linux + GLX=1)"
endif
