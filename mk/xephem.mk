XEPHEM_URL := https://github.com/XEphem/XEphem
XEPHEM_REVISION := f88018d53439edf75b8d92710b8282513ac21a6f
XEPHEM_CLONE_FLAGS ?= --filter=blob:none --no-checkout
XEPHEM_SRC_DIR := $(OUT)/upstream/xephem-src
XEPHEM_SOURCE_STAMP := $(XEPHEM_SRC_DIR)/.source-stamp
XEPHEM_PATCHES := $(sort $(wildcard compat/xephem-patches/*.patch))

XEPHEM_BUILD_DIR := $(OUT)/xephem
XEPHEM_WORK_DIR := $(XEPHEM_BUILD_DIR)/source
XEPHEM_GUI_DIR := $(XEPHEM_WORK_DIR)/GUI/xephem
XEPHEM_BIN := $(XEPHEM_GUI_DIR)/xephem
XEPHEM_LOG := $(abspath $(XEPHEM_BUILD_DIR))/build.log
XEPHEM_SYSROOT := $(XEPHEM_BUILD_DIR)/sysroot
XEPHEM_SYSROOT_STAMP := $(XEPHEM_SYSROOT)/.stamp
# Skip VCS metadata and any stale build products a reused checkout carries.
XEPHEM_TAR_EXCLUDES := --exclude .git --exclude '*.o' --exclude '*.a' \
    --exclude GUI/xephem/xephem

XEPHEM_OPENSSL_CFLAGS := $(shell $(PKG_CONFIG) --cflags openssl 2>/dev/null)
XEPHEM_OPENSSL_LIBS := $(shell $(PKG_CONFIG) --libs openssl 2>/dev/null || printf '%s\n' '-lssl -lcrypto')

XEPHEM_RPATH_FLAGS := $(call app_rpath_ldflags,)

# Relative paths used as prerequisites: they match the in-tree build rules
# (mk/motif.mk for libXm, mk/library.mk for the compat libs), so a clean
# `make xephem` builds those libraries instead of failing with "No rule to make
# target" on an absolute path that matches nothing.
XEPHEM_XLIB_DEPS := \
    $(MOTIF_LIBXM) \
    $(LIBXT_TARGET) \
    $(XEXT_COMPAT_TARGET) \
    $(XMU_COMPAT_TARGET) \
    $(TARGET)
# Absolute paths for the link line: the GUI sub-make runs in XEPHEM_GUI_DIR.
XEPHEM_XLIBS := $(foreach lib,$(XEPHEM_XLIB_DEPS),$(abspath $(lib)))

$(XEPHEM_SOURCE_STAMP): mk/xephem.mk mk/app-template.mk
	$(call git_checkout_pin,$(XEPHEM_URL),$(XEPHEM_SRC_DIR),$(XEPHEM_REVISION),$(XEPHEM_CLONE_FLAGS))
	$(Q)printf '%s\n' '$(XEPHEM_REVISION)' > $@

$(XEPHEM_SYSROOT_STAMP): $(LIBXT_TARGET) $(MOTIF_STAGE_STAMP) mk/xephem.mk mk/app-template.mk
	@echo "  SYSROOT xephem"
	$(Q)rm -rf $(XEPHEM_SYSROOT)
	$(call x11_header_sysroot,$(XEPHEM_SYSROOT),$(OUT)/upstream/include)
	$(call motif_header_sysroot,$(XEPHEM_SYSROOT),$(MOTIF_BUILD_DIR))
	$(Q)touch $@

.PHONY: xephem check-smoke-xephem check-differential-xephem xephem-clean
## Build XEphem against the Motif + libx11-compat stack
xephem: $(XEPHEM_BIN)

$(XEPHEM_BIN): $(XEPHEM_SOURCE_STAMP) $(XEPHEM_PATCHES) $(XEPHEM_SYSROOT_STAMP) \
    $(XEPHEM_XLIB_DEPS)
	@mkdir -p $(XEPHEM_BUILD_DIR)
	$(Q)rm -f $(XEPHEM_LOG)
	$(call stage_work_tree,$(XEPHEM_SRC_DIR),$(XEPHEM_WORK_DIR),$(XEPHEM_TAR_EXCLUDES))
	$(call apply_patches,$(XEPHEM_WORK_DIR),$(XEPHEM_PATCHES))
	@echo "  MAKE    xephem support libs"
	$(Q)for dir in libastro libip libjpegd liblilxml libpng libz; do \
	    env -u MAKEFLAGS -u MFLAGS $(MAKE) -C $(XEPHEM_WORK_DIR)/$$dir \
	        CC='$(CC)' $(call app_log,$(XEPHEM_LOG)); \
	done
	@echo "  MAKE    xephem"
	$(Q)$(motif_runtime_env) env -u MAKEFLAGS -u MFLAGS \
	    $(MAKE) -C $(XEPHEM_GUI_DIR) xephem \
	        CC='$(CC)' \
	        MOTIFI='$(abspath $(XEPHEM_SYSROOT))' \
	        MOTIFL='$(abspath $(OUT))' \
	        PLATI='$(XEPHEM_OPENSSL_CFLAGS) -DXEPHEM_DEFAULT_SHAREDIR=\"$(abspath $(XEPHEM_GUI_DIR))\"' \
	        PLATL='$(XEPHEM_RPATH_FLAGS)' \
	        XLIBS='$(XEPHEM_XLIBS)' \
	        LIBS='$$(XLIBS) $$(LIBLIB) -lm $(XEPHEM_OPENSSL_LIBS)' \
	        $(call app_log,$(XEPHEM_LOG))

XEPHEM_SMOKE_REGION ?= 0,0,1000,700
xephem_ui_lib_path = $(abspath $(OUT))$(if $(SDL_RUNTIME_LIBDIR),:$(SDL_RUNTIME_LIBDIR))
xephem_ui_env = --offscreen \
    $(call ui_lib_env,$(xephem_ui_lib_path)) \
    --env HOME=$(abspath $(UI_SMOKE_OUT_ROOT))/xephem-home

## Run a replay-based XEphem startup smoke check against libx11-compat
check-smoke-xephem: $(UI_SMOKE_OUT_ROOT)/xephem-startup/.stamp

$(UI_SMOKE_OUT_ROOT)/xephem-startup/.stamp: FORCE $(XEPHEM_BIN)
	$(Q)rm -rf $(abspath $(UI_SMOKE_OUT_ROOT))/xephem-startup
	$(Q)mkdir -p $(abspath $(UI_SMOKE_OUT_ROOT))/xephem-home/Library
	$(call ui_replay,xephem-startup,$(abspath $(XEPHEM_BIN)),$(abspath $(XEPHEM_GUI_DIR)),$(XEPHEM_SMOKE_REGION),$(xephem_ui_env))
	$(Q)touch $@

XEPHEM_DIFF_DISPLAY ?= 118
# Calibrated on node11 (OpenMotif 2.3.8): the startup control window
# measures MAE 0.140, changed-pixel 0.387 against the libx11-compat
# stack. XEphem mixes Motif chrome with a custom-drawn sky canvas and
# the two sides render text through different font engines (system core
# / Xft vs SDL_ttf), so the baseline diff sits higher than a chrome-only
# client. Thresholds carry ~40-57% headroom over the measured values for
# runner-to-runner antialiasing / hinting / timing variance while still
# tripping on a blank-window or gross-layout regression.
XEPHEM_DIFF_MAE_THRESHOLD ?= 0.22
XEPHEM_DIFF_CHANGED_THRESHOLD ?= 0.55
XEPHEM_DIFF_SCREENSHOT_REGION ?= $(XEPHEM_SMOKE_REGION)
$(eval $(call app_differential_defaults,XEPHEM,xephem))

## Compare XEphem screenshots for system OpenMotif vs libx11-compat.
check-differential-xephem:
	$(call run_differential,XEPHEM,xephem,XEPHEM_DIFF_SCREENSHOT_REGION)

xephem-clean:
	@echo "  CLEAN   xephem"
	$(Q)rm -rf $(XEPHEM_BUILD_DIR)
