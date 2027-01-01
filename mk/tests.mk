CHECK_BINS := $(OUT)/tests/check $(OUT)/tests/symbol-coverage \
              $(OUT)/tests/test-error-text \
              $(OUT)/tests/test-bitmap-file \
              $(OUT)/tests/test-keyboard-mapping \
              $(OUT)/tests/test-stub6 $(OUT)/tests/test-cut-buffers \
              $(OUT)/tests/test-libxt-link $(OUT)/tests/test-libxt-micro \
              $(OUT)/tests/test-libxt-resources \
              $(OUT)/tests/test-xmu-link \
              $(OUT)/tests/test-ice-sm-link \
              $(OUT)/tests/test-xinerama-link \
              $(OUT)/tests/test-xi-link \
              $(OUT)/tests/test-libxpm-link \
              $(OUT)/tests/test-xft-link \
              $(OUT)/tests/test-xft-bounds $(OUT)/tests/test-font-index \
              $(OUT)/tests/test-xlibint-link \
              $(OUT)/tests/test-xtest
ifeq ($(XCB),1)
CHECK_BINS += $(OUT)/tests/test-xcb-link
CHECK_BINS += $(OUT)/tests/test-xcb-setup
CHECK_BINS += $(OUT)/tests/test-xcb-window $(OUT)/tests/test-xcb-property
CHECK_BINS += $(OUT)/tests/test-xlib-xcb
CHECK_BINS += $(OUT)/tests/test-xcb-events
CHECK_BINS += $(OUT)/tests/test-xcb-drawing
endif
# The GLX tests only exist when the optional GLX layer is built (GLX=1).
# test-glx-link covers the no-provider degrade path; test-glx-provider drives the
# full GLX->EGL translation against the in-tree fake EGL provider.
FAKE_EGL_LIB := $(OUT)/tests/libEGL-fake.so
ifeq ($(GLX),1)
  CHECK_BINS += $(OUT)/tests/test-glx-link $(OUT)/tests/test-glx-provider \
                $(OUT)/tests/test-glx-init-fail
endif
# check-link-xaw builds the libXaw link test separately. check-unit runs it
# only on Linux because a macOS run previously hung before main() while
# loading the libXaw -> libXt -> libXmu chain with SDL_VIDEODRIVER=dummy.
ifeq ($(UNAME_S),Linux)
  CHECK_BINS += $(OUT)/tests/test-libxaw-link
endif
BENCH_BINS := $(OUT)/tests/bench-paths

# Every compat test goes through libX11-compat, which dlopens the host SDL.
# Test binaries already embed build/ as an rpath on Darwin; keep build/ out of
# DYLD_LIBRARY_PATH so the shared libGL.dylib does not get preloaded into SDL's
# non-GL GUI stack by accident. Linux still needs build/ on LD_LIBRARY_PATH.
ifeq ($(UNAME_S),Darwin)
  ifeq ($(strip $(SDL_RUNTIME_LIBDIR)),)
    TEST_RUNTIME_ENV :=
  else
    TEST_RUNTIME_ENV := \
      DYLD_LIBRARY_PATH=$(SDL_RUNTIME_LIBDIR)$${DYLD_LIBRARY_PATH:+:$$DYLD_LIBRARY_PATH}
  endif
else
  ifeq ($(strip $(SDL_RUNTIME_LIBDIR)),)
    TEST_RUNTIME_ENV := \
      LD_LIBRARY_PATH=$(abspath $(OUT))$${LD_LIBRARY_PATH:+:$$LD_LIBRARY_PATH}
  else
    TEST_RUNTIME_ENV := \
      LD_LIBRARY_PATH=$(abspath $(OUT)):$(SDL_RUNTIME_LIBDIR)$${LD_LIBRARY_PATH:+:$$LD_LIBRARY_PATH}
  endif
endif

.PHONY: check-upstream-header-restage check check-unit check-differential check-link-xaw symbol-coverage api-symbol-coverage bench bench-paths check-xcb-reference update-xcb-reference

XCB_REFERENCE_BIN := $(OUT)/tests/probe-system-xcb
XCB_REFERENCE_OUT := tests/data/xcb-reference.txt

.PHONY: check-polygon-reference
POLYGON_REFERENCE_DRIVERS ?= dummy x11
$(OUT)/tests/probe-polygon-system: tests/probe-polygon-reference.c | $(OUT)
	@mkdir -p $(dir $@)
	@echo "  CC      $< (system X11)"
	$(Q)$(CC) $(CFLAGS_EXTRA) $< $$($(PKG_CONFIG) --cflags --libs x11) -o $@

## Compare phased tiled rectangles and clipped polygons with a real X server.
## Run this target for each supported SDL backend; it requires Xvfb and Xlib.
check-polygon-reference: $(OUT)/tests/probe-polygon-system $(OUT)/tests/probe-polygon-reference
	@command -v xvfb-run >/dev/null || { echo "Error: xvfb-run is required" >&2; exit 1; }
	$(Q)set -e; tmp=$$(mktemp -d); trap 'rm -rf "$$tmp"' EXIT; \
	    xvfb-run -a -s '-screen 0 320x240x24 -nolisten tcp' \
	        env -u LD_LIBRARY_PATH $(OUT)/tests/probe-polygon-system >"$$tmp/reference"; \
	    for driver in $(POLYGON_REFERENCE_DRIVERS); do \
	        xvfb-run -a -s '-screen 0 320x240x24 -nolisten tcp' \
	            sh -c 'exec "$$@" 2>&3' sh env SDL_VIDEODRIVER=$$driver $(TEST_RUNTIME_ENV) \
	            $(OUT)/tests/probe-polygon-reference 3>&2 >"$$tmp/actual" || exit $$?; \
	        diff -u "$$tmp/reference" "$$tmp/actual" || exit $$?; \
	        echo "  OK      tiled polygons ($$driver)"; \
	    done

## The benchmark gate accepts noise, reports a step, and rejects other configurations.
.PHONY: check-bench-gate
check-bench-gate:
	$(Q)$(PYTHON) -I tests/test-bench-gate.py

## Restaging one library reads only that library's source archive.
check-upstream-header-restage:
	$(Q)$(PYTHON) -I tests/test-sync-upstream-headers.py

# Keep the system-Xlib and compat binaries separate. SDL diagnostics go to
# stderr, so they cannot contaminate a reference run's pixel stream.
define raster_reference
$(OUT)/tests/probe-$(1)-system: tests/$(2).c tests/probe-hash.h | $(OUT)
	@mkdir -p $$(dir $$@)
	@echo "  CC      $$< (system X11 $(1))"
	$$(Q)$$(CC) $$(CFLAGS_EXTRA) $(3) $$< $$$$($$(PKG_CONFIG) --cflags --libs x11) $(4) -o $$@

$(OUT)/tests/probe-$(1)-compat: tests/$(2).c tests/probe-hash.h $(TARGET)
	@mkdir -p $$(dir $$@)
	@echo "  CC      $$< (compat $(1))"
	$$(Q)$$(CC) $$(CPPFLAGS) $$(FP_CFLAGS) $$(CFLAGS_EXTRA) $(3) $$< \
	    $$(TARGET) $$(LDLIBS) $$(TEST_LDFLAGS) -o $$@

.PHONY: check-$(1)-reference
check-$(1)-reference: $(OUT)/tests/probe-$(1)-system $(OUT)/tests/probe-$(1)-compat
	@command -v xvfb-run >/dev/null || { echo "Error: xvfb-run is required" >&2; exit 1; }
	$$(Q)set -e; tmp=$$$$(mktemp -d); trap 'rm -rf "$$$$tmp"' EXIT; \
	    xvfb-run -a -s '-screen 0 320x240x24 -nolisten tcp' \
	        env -u LD_LIBRARY_PATH $(OUT)/tests/probe-$(1)-system >"$$$$tmp/reference"; \
	    for driver in $$(POLYGON_REFERENCE_DRIVERS); do \
	        xvfb-run -a -s '-screen 0 320x240x24 -nolisten tcp' \
	            sh -c 'exec "$$$$@" 2>&3' sh env SDL_VIDEODRIVER=$$$$driver $$(TEST_RUNTIME_ENV) \
	            $(OUT)/tests/probe-$(1)-compat >"$$$$tmp/actual" 3>&2; \
	        if ! cmp -s "$$$$tmp/reference" "$$$$tmp/actual"; then \
	            diff -u "$$$$tmp/reference" "$$$$tmp/actual" | head -60; exit 1; \
	        fi; \
	        echo "  OK      $(1) ($$$$driver)"; \
	    done
endef

$(eval $(call raster_reference,arcs,probe-polygon-reference,-DPROBE_ARCS))
$(eval $(call raster_reference,solid-arcs,probe-polygon-reference,-DPROBE_ARCS -DPROBE_ARC_SOLID))
$(eval $(call raster_reference,arc-rops,probe-polygon-reference,-DPROBE_ARCS -DPROBE_ARC_ROPS))
$(eval $(call raster_reference,arc-cardinal,probe-polygon-reference,-DPROBE_ARC_CARDINAL))
$(eval $(call raster_reference,arc-horizontal,probe-polygon-reference,-DPROBE_ARC_HORIZONTAL))
$(eval $(call raster_reference,arc-grid,probe-arc-grid))
$(eval $(call raster_reference,arc-large,probe-arc-large))
$(eval $(call raster_reference,arc-noncardinal,probe-arc-large,-DPROBE_ARC_NONCARDINAL))
$(eval $(call raster_reference,ellipses,probe-polygon-reference,-DPROBE_ELLIPSES))
$(eval $(call raster_reference,stroke,probe-polygon-reference,-DPROBE_STROKES))
$(eval $(call raster_reference,wide-groups,probe-polygon-reference,-DPROBE_STROKES -DPROBE_WIDE_GROUPS))
$(eval $(call raster_reference,wide-rects,probe-polygon-reference,-DPROBE_STROKES -DPROBE_WIDE_RECTS))
$(eval $(call raster_reference,wide-tiled-rects,probe-polygon-reference,-DPROBE_STROKES -DPROBE_WIDE_RECTS -DPROBE_WIDE_RECTS_TILED))
$(eval $(call raster_reference,wide-variants,probe-polygon-reference,-DPROBE_STROKES -DPROBE_WIDE_VARIANTS))
$(eval $(call raster_reference,thin-polyline,probe-polygon-reference,-DPROBE_THIN_POLYLINES))
$(eval $(call raster_reference,dashed-polyline,probe-polygon-reference,-DPROBE_DASHED_POLYLINES))
$(eval $(call raster_reference,wide-patterns,probe-polygon-reference,-DPROBE_STROKES -DPROBE_WIDE_PATTERNS))
$(eval $(call raster_reference,wide-dashed-groups,probe-polygon-reference,-DPROBE_STROKES -DPROBE_WIDE_PATTERNS -DPROBE_WIDE_DASHED_GROUPS))
$(eval $(call raster_reference,wide-joins,probe-polygon-reference,-DPROBE_STROKES -DPROBE_WIDE_JOINS))
$(eval $(call raster_reference,bitmap,test-bitmap-file))
$(eval $(call raster_reference,tile-rops,probe-polygon-reference,-DPROBE_TILE_ROPS))
$(eval $(call raster_reference,narrowing,probe-narrowing))
$(eval $(call raster_reference,draw-gaps,probe-draw-gaps))
$(eval $(call raster_reference,copy-source,probe-copy-source,,-lXext))
$(eval $(call raster_reference,clip-mask,probe-clip-mask))
$(eval $(call raster_reference,wide-dashes,probe-dash))
$(eval $(call raster_reference,wide-arcs,probe-arc-dash))
$(eval $(call raster_reference,wide-arc-joins,probe-arc-join))

$(XCB_REFERENCE_BIN): tests/probe-system-xcb.c | $(OUT)
	@mkdir -p $(dir $@)
	@echo "  CC      $< (system XCB)"
	$(Q)$(CC) $(FP_CFLAGS) $(STRICT_CFLAGS) $(CFLAGS_EXTRA) $< \
	    $$($(PKG_CONFIG) --cflags --libs xcb) -o $@

## Regenerate the deterministic system-XCB oracle under an isolated Xvfb.
update-xcb-reference: $(XCB_REFERENCE_BIN)
	@command -v xvfb-run >/dev/null || { echo "Error: xvfb-run is required" >&2; exit 1; }
	$(Q)xvfb-run -a -s '-screen 0 320x240x24 -nolisten tcp' \
	    $(XCB_REFERENCE_BIN) > $(XCB_REFERENCE_OUT).tmp; \
	    mv $(XCB_REFERENCE_OUT).tmp $(XCB_REFERENCE_OUT)

## Compare the core-XCB probe with the checked-in system-XCB oracle.
check-xcb-reference: $(XCB_REFERENCE_BIN) $(XCB_REFERENCE_OUT)
	@command -v xvfb-run >/dev/null || { echo "Error: xvfb-run is required" >&2; exit 1; }
	$(Q)tmp=$$(mktemp -d); trap 'rm -rf "$$tmp"' EXIT; \
	    xvfb-run -a -s '-screen 0 320x240x24 -nolisten tcp' \
	        $(XCB_REFERENCE_BIN) >"$$tmp/actual"; \
	    diff -u $(XCB_REFERENCE_OUT) "$$tmp/actual"

DIFFERENTIAL_TARGETS := check-differential-motif check-differential-violawww \
                        check-differential-xmms
ifeq ($(GLX),1)
  DIFFERENTIAL_TARGETS += check-differential-glx-linux
endif

## Run only the in-tree binary regression tests + api-symbol coverage.
## This is the cheap, sanitizer-friendly subset: no motif autoconf, no
## ViolaWWW build, no replay-driven UI smoke. Use this from CI sanitize
## jobs and from any caller that cannot afford a full motif build under
## CFLAGS_EXTRA flags (e.g. SAN_FLAGS), since the motif autoconf script
## probes for Xutf8TextExtents via a link test that fails when the wrong
## flag set leaks into the upstream configure.
check-unit: $(CHECK_BINS) check-bench-gate check-upstream-header-restage
	@set -e; for test_bin in $(CHECK_BINS); do \
		printf "$(BLUE)RUN$(RESET) %s\n" "$$test_bin"; \
		$(TEST_RUNTIME_ENV) SDL_VIDEODRIVER=dummy LIBX11_COMPAT_STATE_SNAPSHOT_TIMEOUT_SEC=2 $$test_bin; \
	done
	@printf "$(BLUE)RUN$(RESET) %s (SDL-only coverage)\n" "$(OUT)/tests/test-font-index"
	$(Q)env -u LIBX11_COMPAT_REQUIRE_FREETYPE $(TEST_RUNTIME_ENV) SDL_VIDEODRIVER=dummy \
	    LIBX11_COMPAT_NO_FREETYPE=1 $(OUT)/tests/test-font-index
	@printf "$(BLUE)RUN$(RESET) tests/check-api-symbols.py\n"
	$(Q)LIBX11_COMPAT_GLX=$(GLX) $(PYTHON) tests/check-api-symbols.py $(TARGET) tests/api-symbols.txt
	@printf "$(BLUE)RUN$(RESET) tests/check-host-link-audit.py\n"
	$(Q)$(PYTHON) tests/check-host-link-audit.py $(wildcard $(OUT)/lib*-compat.so)
	@printf "$(BLUE)RUN$(RESET) tests/test-assert-image-content.py\n"
	$(Q)$(PYTHON) tests/test-assert-image-content.py
	@printf "$(BLUE)RUN$(RESET) tests/test-assert-checkerboard.py\n"
	$(Q)$(PYTHON) tests/test-assert-checkerboard.py
	@printf "$(BLUE)RUN$(RESET) tests/test-sync-upstream-headers.py\n"
	$(Q)$(PYTHON) -I tests/test-sync-upstream-headers.py
ifeq ($(XCB),1)
	@printf "$(BLUE)RUN$(RESET) tests/test-check-xcb-symbols.py\n"
	$(Q)$(PYTHON) tests/test-check-xcb-symbols.py
	@printf "$(BLUE)RUN$(RESET) scripts/check-xcb-symbols.py\n"
	$(Q)$(PYTHON) scripts/check-xcb-symbols.py $(XCB_COMPAT_TARGET) \
	    tests/xcb-symbols.txt
endif

ifeq ($(SDL_BACKEND),sdl3)
.PHONY: check-sdl3-x11-headless check-sdl3-x11-wm check-sdl3-x11-isolation
## Check that SDL3's X11 driver finds the server's extensions and that no host X
## library binds to this one. Needs glibc, whose loader writes the trace, and an
## SDL3 built with SDL3_X11=ON.
check-sdl3-x11-isolation: $(OUT)/tests/probe-sdl3-x11
	@command -v xvfb-run >/dev/null || { echo "Error: xvfb-run is required" >&2; exit 1; }
	$(Q)xvfb-run -a -s '-screen 0 320x240x24 -nolisten tcp' \
	    env -u SDL_VIDEO_DRIVER $(TEST_RUNTIME_ENV) SDL_VIDEODRIVER=x11 \
	    $(PYTHON) scripts/audit-sdl3-x11-bindings.py --require-isolated \
	    --run $(OUT)/tests/probe-sdl3-x11
	$(Q)xvfb-run -a -s '-screen 0 320x240x24 -nolisten tcp' \
	    env $(TEST_RUNTIME_ENV) SDL_VIDEO_DRIVER=dummy \
	    $(PYTHON) scripts/audit-sdl3-x11-bindings.py --require-isolated \
	    --run $(OUT)/tests/probe-sdl3-x11 --hint-override

## Run the Xlib unit binary on SDL3's native X11 driver under bare Xvfb.
check-sdl3-x11-headless: $(OUT)/tests/check
	@command -v xvfb-run >/dev/null || { echo "Error: xvfb-run is required" >&2; exit 1; }
	$(Q)xvfb-run -a -s '-screen 0 1024x768x24 -nolisten tcp' \
	    env $(TEST_RUNTIME_ENV) SDL_VIDEODRIVER=x11 \
	    LIBX11_COMPAT_TEST_X11_NO_WM=1 LIBX11_COMPAT_STATE_SNAPSHOT_TIMEOUT_SEC=2 \
	    $(OUT)/tests/check

## Run the fullscreen regression with Openbox acknowledging native requests.
## Use SDL's software renderer so Xvfb needs no graphics acceleration.
check-sdl3-x11-wm: $(OUT)/tests/check
	@for tool in xvfb-run openbox xprop; do \
	    command -v "$$tool" >/dev/null || { echo "Error: $$tool is required" >&2; exit 1; }; \
	done
	$(Q)xvfb-run -a -s '-screen 0 1024x768x24 -nolisten tcp' sh -eu -c '\
	    config=$$(mktemp -d); \
	    XDG_CONFIG_HOME="$$config" openbox & wm=$$!; \
	    cleanup() { \
	        kill "$$wm" 2>/dev/null || true; wait "$$wm" 2>/dev/null || true; \
	        rm -rf -- "$$config"; \
	    }; \
	    trap cleanup EXIT; \
	    attempts=0; \
	    until xprop -root _NET_SUPPORTED | grep -qw _NET_WM_STATE_FULLSCREEN; do \
	        kill -0 "$$wm" 2>/dev/null || { echo "Error: Openbox exited" >&2; exit 1; }; \
	        attempts=$$((attempts + 1)); \
	        if [ "$$attempts" -eq 50 ]; then \
	            echo "Error: Openbox did not advertise fullscreen support" >&2; exit 1; \
	        fi; \
	        sleep 0.1; \
	    done; \
	    "$$@"' sh \
	    env -u LIBX11_COMPAT_TEST_X11_NO_WM $(TEST_RUNTIME_ENV) \
	    SDL_VIDEODRIVER=x11 SDL_RENDER_DRIVER=software \
	    LIBX11_COMPAT_TEST_FULLSCREEN_ONLY=1 $(OUT)/tests/check
endif

## Full local regression suite: unit tests, motif link/demos gates, the
## replay smoke tier, and the SSH-backed differential screenshots. The
## sub-targets are invoked via $(MAKE) so progress markers stay ordered
## under -jN; failing prereqs surface inside the recipe rather than at
## dependency resolution.
check: check-unit
	@printf "$(BLUE)RUN$(RESET) check-link-motif\n"
	$(Q)$(MAKE) --no-print-directory check-link-motif
	@printf "$(BLUE)RUN$(RESET) check-demos-motif\n"
	$(Q)$(MAKE) --no-print-directory check-demos-motif
	@printf "$(BLUE)RUN$(RESET) check-glx\n"
	$(Q)$(MAKE) --no-print-directory check-glx
	@printf "$(BLUE)RUN$(RESET) check-smoke\n"
	$(Q)$(MAKE) --no-print-directory check-smoke
	@printf "$(BLUE)RUN$(RESET) check-differential\n"
	$(Q)$(MAKE) --no-print-directory check-differential

## GLX render tier: the desktop-GL-over-EGL/ANGLE screenshot gates (the Mesa
## xdemos and Motif paperplane). Both sub-targets self-skip when GLX=0 or the
## runtime provider (ANGLE) is absent, so this is safe in any configuration and
## is the single entry point for the GLX rendering checks.
.PHONY: check-glx
check-glx:
	@printf "$(BLUE)RUN$(RESET) check-mesa-demos\n"
	$(Q)$(MAKE) --no-print-directory check-mesa-demos
	@printf "$(BLUE)RUN$(RESET) check-paperplane-macos\n"
	$(Q)$(MAKE) --no-print-directory check-paperplane-macos
	@printf "$(BLUE)RUN$(RESET) check-paperplane-linux\n"
	$(Q)$(MAKE) --no-print-directory check-paperplane-linux
	@printf "$(BLUE)RUN$(RESET) check-gl4es-wrap\n"
	$(Q)$(MAKE) --no-print-directory check-gl4es-wrap
	@printf "$(BLUE)RUN$(RESET) check-glx-direct\n"
	$(Q)$(MAKE) --no-print-directory check-glx-direct

## Run all system-libX11-vs-libx11-compat differential checks
check-differential: $(DIFFERENTIAL_TARGETS)

## GLX differential: render fixed GLES2 cases (single-context and a two-context
## switch) through our GLX layer and through direct EGL on the same system Mesa
## driver under Xvfb, and assert the readbacks are identical (see
## scripts/run-glx-differential-tests.py). Runs over
## SSH to a Linux host by default; GLX_DIFF_LOCAL=1 runs it on this host instead
## (the CI path, where the runner already has Mesa + Xvfb).
.PHONY: check-differential-glx-linux
check-differential-glx-linux:
	$(Q)$(PYTHON) scripts/run-glx-differential-tests.py \
	    $(if $(filter 1 yes true,$(GLX_DIFF_LOCAL)),--local)

## Build the Athena libXaw link-test binary.
check-link-xaw: $(OUT)/tests/test-libxaw-link

## Run exported-symbol coverage checks
symbol-coverage: $(OUT)/tests/symbol-coverage api-symbol-coverage
	$(TEST_RUNTIME_ENV) SDL_VIDEODRIVER=dummy $(OUT)/tests/symbol-coverage

api-symbol-coverage: $(TARGET) tests/api-symbols.txt tests/check-api-symbols.py
	LIBX11_COMPAT_GLX=$(GLX) $(PYTHON) tests/check-api-symbols.py $(TARGET) tests/api-symbols.txt

## Run all local benchmark suites
bench:
	@printf "$(BLUE)RUN$(RESET) bench-paths\n"
	$(Q)$(MAKE) --no-print-directory bench-paths
	@printf "$(BLUE)RUN$(RESET) bench-x11perf\n"
	$(Q)$(MAKE) --no-print-directory bench-x11perf

## Startup phases, one fresh process per sample, as JSON rows for bench-gate.
## The font path is the small fixture, so the first font lookup scans the same
## files on every machine. BENCH_STARTUP_SAMPLES sets how many processes run.
BENCH_STARTUP_SAMPLES ?= 5
.PHONY: bench-startup
bench-startup: $(OUT)/tests/bench-startup
	$(Q)test "$(BENCH_STARTUP_SAMPLES)" -ge 1 2>/dev/null || \
	    { echo "BENCH_STARTUP_SAMPLES must be a positive integer" >&2; exit 1; }; \
	for i in $$(seq $(BENCH_STARTUP_SAMPLES)); do \
	    env SDL_VIDEODRIVER=dummy LIBX11_COMPAT_FONT_PATH=tests/data/font-index \
	        $(TEST_RUNTIME_ENV) $(OUT)/tests/bench-startup || exit 1; \
	done

## Run focused in-tree path/event microbenchmarks
bench-paths: $(BENCH_BINS)
	$(Q)env SDL_VIDEODRIVER=dummy $(TEST_RUNTIME_ENV) $(OUT)/tests/bench-paths $(BENCH_PATHS_ARGS)

# libXt-aware tests need both the upstream libXt headers (staged under
# $(OUT)/upstream/include) and a link line that pulls in libXt-compat.so
# *and* libX11-compat.so. They are compiled with the libxt-build config.h
# the same way the libXt translation units are, so XT_NO_SM stays defined
# and the public Xt headers see consistent feature flags. -rpath-link
# silences a Linux-only warning where ld walks libXt-compat.so's
# DT_NEEDED entries while linking the test and cannot find the sibling
# libX11-compat.so on a default -L path.
LIBXT_TEST_LDFLAGS :=
ifeq ($(UNAME_S),Linux)
  LIBXT_TEST_LDFLAGS += -Wl,-rpath-link,$(OUT)
endif
TEST_LDFLAGS :=
ifeq ($(UNAME_S),Linux)
  TEST_LDFLAGS += -Wl,-rpath,$(abspath $(OUT))
endif
ifeq ($(UNAME_S),Darwin)
  TEST_LDFLAGS += -Wl,-rpath,$(abspath $(OUT))
endif
$(OUT)/tests/test-libxt-%: tests/test-libxt-%.c $(LIBXT_TARGET) $(TARGET)
	@mkdir -p $(dir $@)
	@echo "  CC      $<"
	$(Q)$(CC) $(LIBXT_CPPFLAGS) $(FP_CFLAGS) $(CFLAGS_EXTRA) $< \
	    $(LIBXT_TARGET) $(TARGET) $(LDLIBS) $(LIBXT_TEST_LDFLAGS) \
	    $(TEST_LDFLAGS) -o $@

$(OUT)/tests/test-libxpm-%: tests/test-libxpm-%.c $(LIBXPM_TARGET) $(TARGET)
	@mkdir -p $(dir $@)
	@echo "  CC      $<"
	$(Q)$(CC) $(CPPFLAGS) $(FP_CFLAGS) $(CFLAGS_EXTRA) $< \
	    $(LIBXPM_TARGET) $(TARGET) $(LDLIBS) $(TEST_LDFLAGS) -o $@

$(OUT)/tests/test-xmu-link: tests/test-xmu-link.c $(XMU_COMPAT_TARGET) $(LIBXT_TARGET) $(TARGET)
	@mkdir -p $(dir $@)
	@echo "  CC      $<"
	$(Q)$(CC) $(LIBXT_CPPFLAGS) $(FP_CFLAGS) $(CFLAGS_EXTRA) $< \
	    $(XMU_COMPAT_TARGET) $(LIBXT_TARGET) $(TARGET) $(LDLIBS) \
	    $(LIBXT_TEST_LDFLAGS) $(TEST_LDFLAGS) -o $@

$(OUT)/tests/test-xinerama-link: tests/test-xinerama-link.c $(XINERAMA_COMPAT_TARGET) $(TARGET)
	@mkdir -p $(dir $@)
	@echo "  CC      $<"
	$(Q)$(CC) $(CPPFLAGS) $(FP_CFLAGS) $(CFLAGS_EXTRA) $< \
	    $(XINERAMA_COMPAT_TARGET) $(TARGET) $(LDLIBS) $(TEST_LDFLAGS) \
	    -o $@

$(OUT)/tests/test-xi-link: tests/test-xi-link.c $(XI_COMPAT_TARGET) $(TARGET)
	@mkdir -p $(dir $@)
	@echo "  CC      $<"
	$(Q)$(CC) $(CPPFLAGS) $(FP_CFLAGS) $(CFLAGS_EXTRA) $< \
	    $(XI_COMPAT_TARGET) $(TARGET) $(LDLIBS) $(TEST_LDFLAGS) -o $@

$(OUT)/tests/test-xft-link $(OUT)/tests/test-xft-bounds $(OUT)/tests/test-font-index: $(OUT)/tests/%: tests/%.c $(XFT_COMPAT_TARGET) $(TARGET)
	@mkdir -p $(dir $@)
	@echo "  CC      $<"
	$(Q)$(CC) $(CPPFLAGS) $(FP_CFLAGS) $(CFLAGS_EXTRA) $< \
	    $(XFT_COMPAT_TARGET) $(TARGET) $(LDLIBS) $(TEST_LDFLAGS) -o $@

$(OUT)/tests/test-libxaw-link: tests/test-libxaw-link.c $(LIBXAW_TARGET) \
    $(LIBXT_TARGET) $(TARGET)
	@mkdir -p $(dir $@)
	@echo "  CC      $<"
	$(Q)$(CC) $(LIBXAW_CPPFLAGS) $(FP_CFLAGS) $(CFLAGS_EXTRA) $< \
	    $(LIBXAW_TARGET) $(LIBXT_TARGET) $(XMU_COMPAT_TARGET) \
	    $(LIBXPM_TARGET) $(TARGET) $(LDLIBS) $(LIBXT_TEST_LDFLAGS) \
	    $(TEST_LDFLAGS) -o $@

$(OUT)/tests/test-ice-sm-link: tests/test-ice-sm-link.c \
    $(SM_COMPAT_TARGET) $(ICE_COMPAT_TARGET)
	@mkdir -p $(dir $@)
	@echo "  CC      $<"
	$(Q)$(CC) $(CPPFLAGS) $(FP_CFLAGS) $(CFLAGS_EXTRA) $< \
	    $(SM_COMPAT_TARGET) $(ICE_COMPAT_TARGET) $(LDLIBS) \
	    $(TEST_LDFLAGS) -o $@

## symbol-coverage references both libX11 and libXft symbols, so it must
## link against libXft-compat.so in addition to $(TARGET). The generic
## tests/%.c rule below only adds $(TARGET), so the explicit rule comes
## first to win pattern-precedence.
$(OUT)/tests/symbol-coverage: tests/symbol-coverage.c $(TARGET) $(XFT_COMPAT_TARGET)
	@mkdir -p $(dir $@)
	@echo "  CC      $<"
	$(Q)$(CC) $(CPPFLAGS) $(FP_CFLAGS) $(CFLAGS_EXTRA) $< \
	    $(TARGET) $(XFT_COMPAT_TARGET) $(LDLIBS) $(TEST_LDFLAGS) -o $@

# The fake EGL provider is a standalone loadable object (no libX11-compat link);
# test-glx-provider dlopens it at runtime via LIBX11_COMPAT_EGL. The absolute
# path is baked in so the test resolves it regardless of the working directory.
$(FAKE_EGL_LIB): tests/fake-egl.c
	@mkdir -p $(dir $@)
	@echo "  LD      $@"
	$(Q)$(CC) $(CPPFLAGS) $(FP_CFLAGS) $(CFLAGS_EXTRA) -shared -o $@ $<

$(OUT)/tests/test-glx-provider: tests/test-glx-provider.c $(TARGET) $(FAKE_EGL_LIB)
	@mkdir -p $(dir $@)
	@echo "  CC      $<"
	$(Q)$(CC) $(CPPFLAGS) -DFAKE_EGL_PATH=\"$(abspath $(FAKE_EGL_LIB))\" \
	    $(FP_CFLAGS) $(CFLAGS_EXTRA) $< $(TARGET) $(LDLIBS) $(TEST_LDFLAGS) -o $@

$(OUT)/tests/test-glx-init-fail: tests/test-glx-init-fail.c $(TARGET) $(FAKE_EGL_LIB)
	@mkdir -p $(dir $@)
	@echo "  CC      $<"
	$(Q)$(CC) $(CPPFLAGS) -DFAKE_EGL_PATH=\"$(abspath $(FAKE_EGL_LIB))\" \
	    $(FP_CFLAGS) $(CFLAGS_EXTRA) $< $(TARGET) $(LDLIBS) $(TEST_LDFLAGS) -o $@

# check, test-xtest and bench-paths are whitebox tests: they call core internals
# directly.
# Linking them against the fat test twin (libX11-compat-test.so) instead of the
# pinned .so keeps those ~50 internals out of the shipped library's export list.
# The twin, not the bare objects, because on Linux the whitebox binary shares a
# process with the system libX11.so.6 that SDL2 loads; only a -Bsymbolic shared
# library (which an executable cannot be) keeps our lock/event globals from being
# interposed by it. Everything else links the pinned .so via the rule below.
#
# The twin only exists on the native .so build; under WASM=1 X11_TEST_LIB is
# empty, so fall back to $(TARGET), which is the full-symbol static archive
# there (no export pinning, no system libX11 to interpose) exactly as the
# generic rule linked these before this change.
X11_WHITEBOX_LIB := $(if $(X11_TEST_LIB),$(X11_TEST_LIB),$(TARGET))
$(OUT)/tests/check $(OUT)/tests/test-xtest: $(OUT)/tests/%: tests/%.c $(X11_WHITEBOX_LIB)
	@mkdir -p $(dir $@)
	@echo "  CC      $<"
	$(Q)$(CC) $(CPPFLAGS) $(FP_CFLAGS) $(CFLAGS_EXTRA) $< $(X11_WHITEBOX_LIB) \
	    $(LDLIBS) $(TEST_LDFLAGS) -o $@

# bench-paths also draws Xft text, so it links libXft-compat as well.
$(OUT)/tests/bench-paths: tests/bench-paths.c $(X11_WHITEBOX_LIB) $(XFT_COMPAT_TARGET)
	@mkdir -p $(dir $@)
	@echo "  CC      $<"
	$(Q)$(CC) $(CPPFLAGS) $(FP_CFLAGS) $(CFLAGS_EXTRA) $< $(X11_WHITEBOX_LIB) \
	    $(XFT_COMPAT_TARGET) $(LDLIBS) $(TEST_LDFLAGS) -o $@

$(OUT)/tests/%: tests/%.c $(TARGET)
	@mkdir -p $(dir $@)
	@echo "  CC      $<"
	$(Q)$(CC) $(CPPFLAGS) $(FP_CFLAGS) $(CFLAGS_EXTRA) $< $(TARGET) \
	    $(LDLIBS) $(TEST_LDFLAGS) -o $@

ifeq ($(XCB),1)
$(OUT)/tests/test-xcb-setup: tests/test-xcb-setup.c $(XCB_COMPAT_OBJS) $(TARGET)
	@mkdir -p $(dir $@)
	@echo "  CC      $<"
	$(Q)$(CC) $(CPPFLAGS) $(FP_CFLAGS) $(STRICT_CFLAGS) $(CFLAGS_EXTRA) $< \
	    $(XCB_COMPAT_OBJS) $(TARGET) $(LDLIBS) $(TEST_LDFLAGS) -o $@

XCB_TESTS := test-xcb-link test-xcb-window test-xcb-property test-xcb-drawing \
             test-xlib-xcb test-xcb-events

# One recipe; each test names the libraries it needs and nothing more, so the
# link test keeps proving that libxcb-compat resolves on its own.
$(OUT)/tests/test-xcb-link: XCB_TEST_LIBS := -lxcb-compat
$(OUT)/tests/test-xcb-window $(OUT)/tests/test-xcb-property \
$(OUT)/tests/test-xcb-drawing: XCB_TEST_LIBS := -lxcb-compat -lX11-compat
$(OUT)/tests/test-xlib-xcb $(OUT)/tests/test-xcb-events: \
    XCB_TEST_LIBS := -lX11-xcb-compat -lxcb-compat -lX11-compat

$(addprefix $(OUT)/tests/,$(XCB_TESTS)): $(OUT)/tests/%: tests/%.c \
    $(X11_XCB_COMPAT_TARGET) $(XCB_COMPAT_TARGET) $(TARGET)
	@mkdir -p $(dir $@)
	@echo "  CC      $<"
	$(Q)$(CC) $(CPPFLAGS) $(FP_CFLAGS) $(STRICT_CFLAGS) $(CFLAGS_EXTRA) $< \
	    -L$(OUT) $(XCB_TEST_LIBS) $(TEST_LDFLAGS) -o $@
endif
