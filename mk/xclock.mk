# Build xclock-1.1.1 against the libx11-compat / libXt-compat /
# libXaw-compat / libXmu-compat shim soname set. xclock is an autoconf
# project, so the recipe stages a fresh source tree per make invocation
# then runs the bundled configure with PKG_CONFIG_PATH pointing at
# build/pkgconfig/ so it finds xaw7.pc / xmu.pc / xt.pc / x11.pc /
# xproto.pc rather than the host's system libX11.

XCLOCK_VERSION := 1.1.1
XCLOCK_URL := https://www.x.org/releases/individual/app/xclock-$(XCLOCK_VERSION).tar.xz
XCLOCK_SHA256 := df7ceabf8f07044a2fde4924d794554996811640a45de40cb12c2cf1f90f742c
XCLOCK_TARBALL := $(UPSTREAM_CACHE_DIR)/xclock-$(XCLOCK_VERSION).tar.xz
XCLOCK_DIR := $(OUT)/upstream/xclock-$(XCLOCK_VERSION)
XCLOCK_SOURCE_STAMP := $(XCLOCK_DIR)/.source-stamp
XCLOCK_BUILD_DIR := $(OUT)/xclock
XCLOCK_WORK_DIR := $(XCLOCK_BUILD_DIR)/source
XCLOCK_BIN := $(XCLOCK_WORK_DIR)/xclock
XCLOCK_LOG := $(abspath $(XCLOCK_BUILD_DIR))/build.log
XCLOCK_PATCHES := $(sort $(wildcard compat/xclock-patches/*.patch))

XCLOCK_LDFLAGS := -L$(abspath $(OUT)) $(call app_rpath_ldflags,)

# The xkb path needs xkbfile.pc which we do not stub, and the Xft path
# pulls libXrender + libXft into the link line; libXrender is not
# packaged here (the Xrender.h shim is header-only) so xft pkg-config
# would resolve but the final link would fail. Disable both at configure
# time; xclock falls back to its non-Xft glyph rendering.
XCLOCK_CONFIGURE_FLAGS := \
    --without-xkb \
    --without-xft

$(XCLOCK_TARBALL): | $(UPSTREAM_CACHE_DIR)
	$(call fetch_tarball,$(XCLOCK_URL),$(XCLOCK_SHA256))

$(XCLOCK_SOURCE_STAMP): $(XCLOCK_TARBALL) mk/xclock.mk mk/app-template.mk
	$(call extract_tarball,$(XCLOCK_TARBALL),$(XCLOCK_DIR))
	$(Q)touch $@

.PHONY: xclock xclock-clean
## Build xclock against the libx11-compat shim stack
xclock: $(XCLOCK_BIN)

$(XCLOCK_BIN): $(XCLOCK_SOURCE_STAMP) $(XCLOCK_PATCHES) $(PKGCONFIG_FILES) \
    $(LIBXAW_TARGET) $(LIBXT_TARGET) $(XMU_COMPAT_TARGET) \
    $(LIBXPM_TARGET) $(TARGET)
	@mkdir -p $(XCLOCK_BUILD_DIR)
	$(call stage_work_tree,$(XCLOCK_DIR),$(XCLOCK_WORK_DIR))
	$(call apply_patches,$(XCLOCK_WORK_DIR),$(XCLOCK_PATCHES))
	@echo "  CONF    xclock"
	$(Q)cd $(XCLOCK_WORK_DIR) && \
	    PKG_CONFIG_PATH=$(abspath $(PKGCONFIG_DIR)) \
	    CC='$(CC)' \
	    CFLAGS='$(CFLAGS) $(CFLAGS_EXTRA)' \
	    LDFLAGS='$(XCLOCK_LDFLAGS)' \
	    ./configure --prefix=$(abspath $(XCLOCK_BUILD_DIR))/install \
	        $(XCLOCK_CONFIGURE_FLAGS) $(call app_log,$(XCLOCK_LOG))
	@echo "  MAKE    xclock"
	$(Q)$(MAKE) -C $(XCLOCK_WORK_DIR) $(call app_log,$(XCLOCK_LOG))

xclock-clean:
	@echo "  CLEAN   xclock"
	$(Q)rm -rf $(XCLOCK_BUILD_DIR)

# Pin xclock at a known geometry so the dial-region assertion crops the
# right pixels regardless of host WM. 160x160 matches xclock's default
# square preferred geometry.
XCLOCK_SMOKE_GEOMETRY ?= 160x160+0+0
XCLOCK_SMOKE_REGION   ?= 0,0,160,160

.PHONY: check-smoke-xclock
## Run replay-based xclock smoke checks against libx11-compat
## (startup dial + per-tick second-hand redraw). Opt-in for now: the
## 20-consecutive-run gate per TODO.md "Athena widget stack" Tier 2 is
## not yet cleared, so this target is NOT promoted into the main
## check-smoke aggregate.
check-smoke-xclock: $(UI_SMOKE_OUT_ROOT)/xclock-startup/.stamp \
                    $(UI_SMOKE_OUT_ROOT)/xclock-tick/.stamp

xclock_smoke_args = --app-arg=-geometry --app-arg=$(XCLOCK_SMOKE_GEOMETRY) \
    $(UI_REPLAY_XVFB) $(call ui_lib_env,$(abspath $(OUT)))

$(UI_SMOKE_OUT_ROOT)/xclock-startup/.stamp $(UI_SMOKE_OUT_ROOT)/xclock-tick/.stamp: \
    $(UI_SMOKE_OUT_ROOT)/xclock-%/.stamp: FORCE $(XCLOCK_BIN)
	$(call ui_replay,xclock-$*,$(abspath $(XCLOCK_BIN)),$(abspath $(XCLOCK_WORK_DIR)),$(XCLOCK_SMOKE_REGION),$(xclock_smoke_args))
	$(Q)touch $@
