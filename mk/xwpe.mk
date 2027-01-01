XWPE_URL := https://github.com/vejeta/xwpe
XWPE_REVISION := 88290d5bb17098c2071408d5a090eecf8f3aba02
XWPE_CLONE_FLAGS ?= --filter=blob:none --no-checkout
XWPE_SRC_DIR := $(OUT)/upstream/xwpe
XWPE_SOURCE_STAMP := $(XWPE_SRC_DIR)/.source-stamp
XWPE_PATCHES := $(sort $(wildcard compat/xwpe-patches/*.patch))

XWPE_BUILD_DIR := $(OUT)/xwpe
XWPE_WORK_DIR := $(XWPE_BUILD_DIR)/source
XWPE_BIN := $(XWPE_WORK_DIR)/xwpe
XWPE_LOG := $(abspath $(XWPE_BUILD_DIR))/build.log
XWPE_LIB_ALIASES := $(XWPE_BUILD_DIR)/lib-aliases
XWPE_LIB_ALIASES_STAMP := $(XWPE_LIB_ALIASES)/.stamp
XWPE_PKG_CONFIG := $(XWPE_BUILD_DIR)/pkg-config
XWPE_LIB_ALIAS_PAIRS := \
    libX11:libX11-compat.so \
    libXft:libXft-compat.so \
    libXext:libXext-compat.so \
    libXrender:libX11-compat.so

XWPE_CPPFLAGS := -I$(abspath include) -I$(abspath $(OUT)/upstream/include)
XWPE_LDFLAGS := -L$(abspath $(XWPE_LIB_ALIASES)) -L$(abspath $(OUT)) \
    $(call app_rpath_ldflags,$(XWPE_LIB_ALIASES))

$(XWPE_SOURCE_STAMP): mk/xwpe.mk mk/app-template.mk
	$(call git_checkout_pin,$(XWPE_URL),$(XWPE_SRC_DIR),$(XWPE_REVISION),$(XWPE_CLONE_FLAGS))
	$(Q)printf '%s\n' '$(XWPE_REVISION)' > $@

$(XWPE_LIB_ALIASES_STAMP): $(TARGET) $(XFT_COMPAT_TARGET) \
    $(XEXT_COMPAT_TARGET) mk/xwpe.mk mk/app-template.mk
	@mkdir -p $(XWPE_LIB_ALIASES)
	$(Q)rm -f $(XWPE_LIB_ALIASES)/libX*.so $(XWPE_LIB_ALIASES)/libX*.dylib
	$(call lib_alias_links,$(XWPE_LIB_ALIASES),$(XWPE_LIB_ALIAS_PAIRS))
	$(Q)touch $@

.PHONY: xwpe check-smoke-xwpe check-differential-xwpe xwpe-clean
## Build xwpe against the libx11-compat + Xft compatibility stack
xwpe: $(XWPE_BIN)

$(XWPE_BIN): $(XWPE_SOURCE_STAMP) $(XWPE_PATCHES) $(PKGCONFIG_FILES) \
    $(XWPE_LIB_ALIASES_STAMP)
	@mkdir -p $(XWPE_BUILD_DIR)
	$(call stage_work_tree,$(XWPE_SRC_DIR),$(XWPE_WORK_DIR),--exclude .git)
	$(call apply_patches,$(XWPE_WORK_DIR),$(XWPE_PATCHES),--fuzz=0 --no-backup-if-mismatch)
	$(Q)printf '%s\n' \
	    '#!/bin/sh' \
	    'for arg do' \
	    '  case "$$arg" in *cairo*|*pangocairo*|vterm|vterm03) exit 1;; esac' \
	    'done' \
	    'exec "$(PKG_CONFIG)" "$$@"' > $(XWPE_PKG_CONFIG)
	$(Q)chmod +x $(XWPE_PKG_CONFIG)
	@echo "  CONF    xwpe"
	$(Q)cd $(XWPE_WORK_DIR) && autoreconf -fi >> $(XWPE_LOG) 2>&1 && \
	    PKG_CONFIG_PATH=$(abspath $(PKGCONFIG_DIR)) \
	    PKG_CONFIG=$(abspath $(XWPE_PKG_CONFIG)) \
	    CC='$(CC)' \
	    CPPFLAGS='$(XWPE_CPPFLAGS)' \
	    CFLAGS='$(CFLAGS) $(CFLAGS_EXTRA)' \
	    LDFLAGS='$(XWPE_LDFLAGS)' \
	    ./configure --prefix=$(abspath $(XWPE_BUILD_DIR))/install \
	        --without-gpm \
	        --x-includes=$(abspath include) \
	        --x-libraries=$(abspath $(XWPE_LIB_ALIASES)) \
	        $(call app_log,$(XWPE_LOG))
	@echo "  MAKE    xwpe"
	$(Q)$(MAKE) -C $(XWPE_WORK_DIR) $(call app_log,$(XWPE_LOG))

XWPE_SMOKE_REGION ?= 0,0,900,650
# The resize test grows the window to 1100x800, so it needs a wider capture
# region than the fixed-geometry startup/input tests to sample the enlarged frame.
XWPE_RESIZE_SMOKE_REGION ?= 0,0,1100,800
xwpe_ui_lib_path = $(abspath $(OUT)):$(abspath $(XWPE_LIB_ALIASES))$(if $(SDL_RUNTIME_LIBDIR),:$(SDL_RUNTIME_LIBDIR))
xwpe_ui_env = --offscreen \
    $(call ui_lib_env,$(xwpe_ui_lib_path)) \
    --env XWPE_LIB=$(abspath $(XWPE_WORK_DIR))
xwpe_smoke_region = $(XWPE_SMOKE_REGION)
xwpe_smoke_extra =
xwpe_fixture_arg = --app-arg $(abspath tests/ui/fixtures/xnedit-fixture.txt)
XWPE_SMOKE_STAMPS := $(patsubst %,$(UI_SMOKE_OUT_ROOT)/xwpe-%/.stamp,startup \
    mouse-dialog popup-close keyboard-edit resize)

## Run replay-based xwpe/xwe startup and input smoke checks against libx11-compat
check-smoke-xwpe: $(UI_SMOKE_OUT_ROOT)/xwe-startup/.stamp $(XWPE_SMOKE_STAMPS)

# xwe is xwpe's editor-first personality of the same binary; it replays the
# startup script.
$(UI_SMOKE_OUT_ROOT)/xwe-startup/.stamp: FORCE $(XWPE_BIN)
	$(Q)rm -rf $(abspath $(UI_SMOKE_OUT_ROOT))/xwe-startup
	$(call ui_replay,xwe-startup,$(abspath $(XWPE_WORK_DIR))/xwe,$(abspath $(XWPE_WORK_DIR)),$(XWPE_SMOKE_REGION),$(xwpe_ui_env),xwpe-startup)
	$(Q)touch $@

# keyboard-edit opens a fixture file; resize needs the wider capture region.
$(UI_SMOKE_OUT_ROOT)/xwpe-keyboard-edit/.stamp: xwpe_smoke_extra = $(xwpe_fixture_arg)
$(UI_SMOKE_OUT_ROOT)/xwpe-resize/.stamp: xwpe_smoke_region = $(XWPE_RESIZE_SMOKE_REGION)
$(XWPE_SMOKE_STAMPS): $(UI_SMOKE_OUT_ROOT)/xwpe-%/.stamp: FORCE $(XWPE_BIN)
	$(Q)rm -rf $(abspath $(UI_SMOKE_OUT_ROOT))/xwpe-$*
	$(call ui_replay,xwpe-$*,$(abspath $(XWPE_BIN)),$(abspath $(XWPE_WORK_DIR)),$(xwpe_smoke_region),$(xwpe_smoke_extra) $(xwpe_ui_env))
	$(Q)touch $@

XWPE_DIFF_DISPLAY ?= 114
# Both sides drive the same patched Xlib chrome render path, but the native
# Xft text path and the compat SDL_ttf path pick slightly different line
# heights, so the File-Manager dialog centers a bit differently and every
# text row carries an antialiasing fringe. That puts the baseline mean
# error near 0.14 and the changed-pixel ratio near 0.24 (measured on
# node11); the thresholds leave headroom for that structural gap plus
# runner-to-runner font variance while still failing on a gross regression
# (a blank pane, an unpainted background, or inverted colors all push the
# error well past these).
XWPE_DIFF_MAE_THRESHOLD ?= 0.24
XWPE_DIFF_CHANGED_THRESHOLD ?= 0.45
XWPE_DIFF_SCREENSHOT_REGION ?= 0,0,660,780
$(eval $(call app_differential_defaults,XWPE,xwpe))

## Build xwpe against system libX11 and libx11-compat, capture the
## File-Manager startup on each, and diff. XWPE_DIFF_LOCAL=1 runs the
## build / capture / compare pipeline on the local host (the CI path);
## otherwise the script SSHes to XWPE_DIFF_REMOTE.
check-differential-xwpe:
	$(call run_differential,XWPE,xwpe,XWPE_DIFF_SCREENSHOT_REGION)

xwpe-clean:
	@echo "  CLEAN   xwpe"
	$(Q)rm -rf $(XWPE_BUILD_DIR)
