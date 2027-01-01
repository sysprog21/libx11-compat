# Build xfig-3.2.9a against the libx11-compat shim stack. xfig's
# configure.ac hardcodes XLIBS="-lXft -lXt -lX11" and stacks on
# -lXmu / -lXaw as needed; it has no PKG_CHECK_MODULES escape for the
# X libraries. Two pieces of glue make this build:
#
#   1. A symlink farm under build/lib-aliases/ that maps each compat
#      soname back to its canonical xorg name (libXft-compat.so -> libXft.so
#      etc). LDFLAGS -L points the linker at that directory before
#      anything else, so -lXft resolves to our shim.
#   2. PKG_CONFIG_PATH points at build/pkgconfig/, so the small set of
#      auxiliary PKG_CHECK_MODULES calls (fontconfig) still succeed.
#
# Many runtime dependencies (libpng/libjpeg/libtiff/ghostscript) are
# optional; we skip them with --without-* / --disable-*. The first cut
# is gated by:
#   --without-xaw3d        no libXaw3d on this host; fall back to xaw7
#   --without-xi           XInput1 is greenfield in libx11-compat
#   --without-xfig-libraries skip the optional xfig-libraries pkg-config
#   --disable-tablet       depends on xi
# Per TODO.md "Athena widget stack" Tier 3, any additional blockers
# (missing Xmu helpers, XGrabServer canvas tearing, XSendEvent routing)
# surface here and get filed as top-level TODO entries; this fragment
# does not paper over them.

XFIG_VERSION := 3.2.9a
XFIG_URL := https://prdownloads.sourceforge.net/mcj/xfig-$(XFIG_VERSION).tar.xz
XFIG_SHA256 := bc572a1881e5e20987ac590158b041ab7803845a9691036d3ba5e982f66d9ca3
XFIG_TARBALL := $(UPSTREAM_CACHE_DIR)/xfig-$(XFIG_VERSION).tar.xz
XFIG_DIR := $(OUT)/upstream/xfig-$(XFIG_VERSION)
XFIG_SOURCE_STAMP := $(XFIG_DIR)/.source-stamp
XFIG_BUILD_DIR := $(OUT)/xfig
XFIG_WORK_DIR := $(XFIG_BUILD_DIR)/source
XFIG_BIN := $(XFIG_WORK_DIR)/src/xfig
XFIG_LOG := $(abspath $(XFIG_BUILD_DIR))/build.log
XFIG_PATCHES := $(sort $(wildcard compat/xfig-patches/*.patch))

# Path where xfig's configure expects to find -lXft / -lX11 etc by their
# canonical xorg names. We stage symlinks here that point back at our
# *-compat.so artifacts. LDFLAGS -L this directory first so the linker
# resolves to the shim before any host /usr/lib copies.
XFIG_LIB_ALIASES := $(XFIG_BUILD_DIR)/lib-aliases
XFIG_LIB_ALIASES_STAMP := $(XFIG_LIB_ALIASES)/.stamp
XFIG_LIB_ALIAS_PAIRS := \
    libX11:libX11-compat.so \
    libXt:libXt-compat.so \
    libXmu:libXmu-compat.so \
    libXaw:libXaw-compat.so \
    libXaw7:libXaw-compat.so \
    libXpm:libXpm-compat.so \
    libXft:libXft-compat.so \
    libXext:libXext-compat.so

# Bake both build/ and the lib-aliases farm into the rpath: without the farm
# on it, ld.so cannot resolve the canonical SONAMEs xfig's DT_NEEDED embeds
# and xfig exits with 127 in CI.
XFIG_LDFLAGS := \
    -L$(abspath $(XFIG_LIB_ALIASES)) \
    -L$(abspath $(OUT)) \
    $(call app_rpath_ldflags,$(XFIG_LIB_ALIASES))

XFIG_CPPFLAGS := \
    -I$(abspath include) \
    -I$(abspath $(OUT)/upstream/include) \
    -I$(abspath include/libxt-build)
# resources.h uses caddr_t, which on glibc is gated behind _DEFAULT_SOURCE
# (or the legacy _BSD_SOURCE). Apple's libc exposes it unconditionally
# via <sys/types.h>, so local builds pass without the macro. Set it
# here so Ubuntu's clang stops failing d_arc / d_ellipse with "unknown
# type name 'caddr_t'".
XFIG_CPPFLAGS += -D_DEFAULT_SOURCE

XFIG_CONFIGURE_FLAGS := \
    --without-xaw3d \
    --without-xi \
    --without-xfig-libraries \
    --disable-tablet

# The SourceForge prdownloads redirect is the flaky mirror fetch_tarball's
# retries exist for.
$(XFIG_TARBALL): | $(UPSTREAM_CACHE_DIR)
	$(call fetch_tarball,$(XFIG_URL),$(XFIG_SHA256))

$(XFIG_SOURCE_STAMP): $(XFIG_TARBALL) mk/xfig.mk mk/app-template.mk
	$(call extract_tarball,$(XFIG_TARBALL),$(XFIG_DIR))
	$(Q)touch $@

# Depending on the shim targets keeps the symlinks pointing at fresh builds.
$(XFIG_LIB_ALIASES_STAMP): $(LIBXAW_TARGET) $(LIBXT_TARGET) \
    $(XFT_COMPAT_TARGET) $(XMU_COMPAT_TARGET) $(LIBXPM_TARGET) \
    $(XEXT_COMPAT_TARGET) $(TARGET) mk/xfig.mk mk/app-template.mk
	@mkdir -p $(XFIG_LIB_ALIASES)
	$(Q)rm -f $(XFIG_LIB_ALIASES)/libX*.so $(XFIG_LIB_ALIASES)/libX*.dylib
	$(call lib_alias_links,$(XFIG_LIB_ALIASES),$(XFIG_LIB_ALIAS_PAIRS))
	$(Q)touch $@

.PHONY: xfig check-differential-xfig xfig-clean
## Build xfig against the libx11-compat shim stack
xfig: $(XFIG_BIN)

$(XFIG_BIN): $(XFIG_SOURCE_STAMP) $(XFIG_PATCHES) $(PKGCONFIG_FILES) \
    $(XFIG_LIB_ALIASES_STAMP)
	@mkdir -p $(XFIG_BUILD_DIR)
	$(call stage_work_tree,$(XFIG_DIR),$(XFIG_WORK_DIR))
	$(call apply_patches,$(XFIG_WORK_DIR),$(XFIG_PATCHES))
	@echo "  CONF    xfig"
	$(Q)cd $(XFIG_WORK_DIR) && \
	    PKG_CONFIG_PATH=$(abspath $(PKGCONFIG_DIR)) \
	    CC='$(CC)' \
	    CFLAGS='$(CFLAGS) $(CFLAGS_EXTRA)' \
	    CPPFLAGS='$(XFIG_CPPFLAGS)' \
	    LDFLAGS='$(XFIG_LDFLAGS)' \
	    XCPPFLAGS='$(XFIG_CPPFLAGS)' \
	    XLDFLAGS='-L$(abspath $(XFIG_LIB_ALIASES))' \
	    ./configure --prefix=$(abspath $(XFIG_BUILD_DIR))/install \
	        $(XFIG_CONFIGURE_FLAGS) $(call app_log,$(XFIG_LOG))
	@echo "  MAKE    xfig"
	$(Q)$(MAKE) -C $(XFIG_WORK_DIR) $(call app_log,$(XFIG_LOG))

xfig-clean:
	@echo "  CLEAN   xfig"
	$(Q)rm -rf $(XFIG_BUILD_DIR)

XFIG_DIFF_DISPLAY ?= 108
XFIG_DIFF_MAE_THRESHOLD ?= 0.16
XFIG_DIFF_CHANGED_THRESHOLD ?= 0.42
XFIG_DIFF_SCREENSHOT_REGION ?= 0,0,1024,768
$(eval $(call app_differential_defaults,XFIG,xfig))

## Compare Xfig screenshots for system libX11 vs libx11-compat. Set
## XFIG_DIFF_LOCAL=1 to run the build / capture / compare pipeline on
## the current host (used by the GitHub Actions differential workflow);
## otherwise the script SSHes to XFIG_DIFF_REMOTE.
check-differential-xfig:
	$(call run_differential,XFIG,xfig,XFIG_DIFF_SCREENSHOT_REGION)

XFIG_SMOKE_GEOMETRY ?= 1024x768+0+0
XFIG_SMOKE_REGION   ?= 0,0,1024,768
XFIG_SMOKE_STAMPS := $(patsubst %,$(UI_SMOKE_OUT_ROOT)/xfig-%/.stamp,startup draw-line)
xfig_smoke_args = --app-arg=-geometry --app-arg=$(XFIG_SMOKE_GEOMETRY) \
    $(UI_REPLAY_XVFB) $(call ui_lib_env,$(abspath $(OUT)))

.PHONY: check-smoke-xfig
## Run replay-based xfig smoke checks against libx11-compat
## (startup paint + line-draw rubber-band). Opt-in for now: TODO.md
## "Athena widget stack" Tier 3 requires 20 consecutive runs across
## local + remote before promotion into the main check-smoke flow.
check-smoke-xfig: $(XFIG_SMOKE_STAMPS)

$(XFIG_SMOKE_STAMPS): $(UI_SMOKE_OUT_ROOT)/xfig-%/.stamp: FORCE $(XFIG_BIN)
	$(call ui_replay,xfig-$*,$(abspath $(XFIG_BIN)),$(abspath $(XFIG_WORK_DIR)),$(XFIG_SMOKE_REGION),$(xfig_smoke_args))
	$(Q)touch $@
