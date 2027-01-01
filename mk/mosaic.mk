MOSAIC_URL := https://github.com/thentenaar/mosaic-ng
MOSAIC_REVISION ?= 60b9c0e9e76d249d847b459238efcb3a28225af6
MOSAIC_CLONE_FLAGS ?= --filter=blob:none --no-checkout
MOSAIC_DIR := $(OUT)/upstream/mosaic
MOSAIC_SOURCE_STAMP := $(MOSAIC_DIR)/.source-stamp
MOSAIC_BUILD_DIR := $(OUT)/mosaic
MOSAIC_WORK_DIR := $(MOSAIC_BUILD_DIR)/source
MOSAIC_BIN := $(MOSAIC_WORK_DIR)/src/Mosaic
MOSAIC_MOTIF_PREFIX := $(MOSAIC_BUILD_DIR)/motif-prefix
MOSAIC_MOTIF_INCLUDE := $(MOSAIC_MOTIF_PREFIX)/include
MOSAIC_MOTIF_INCLUDE_STAMP := $(MOSAIC_MOTIF_INCLUDE)/.stamp
MOSAIC_LOG := $(abspath $(MOSAIC_BUILD_DIR))/build.log
MOSAIC_HOME_URL ?= http://info.cern.ch/
MOSAIC_HOME_DEFINE := -DHOME_PAGE_DEFAULT=\\\"$(MOSAIC_HOME_URL)\\\"
MOSAIC_SMOKE_URL := file://localhost$(abspath tests/ui/fixtures/mosaic/index.html)
MOSAIC_LINK_SMOKE_URL := file://localhost$(abspath tests/ui/fixtures/mosaic/link-index.html)
MOSAIC_PATCHES := $(sort $(wildcard compat/mosaic-patches/*.patch))
# Skip VCS metadata and any stale build products a reused checkout carries.
MOSAIC_TAR_EXCLUDES := --exclude .git --exclude '*.o' --exclude '*.a' \
    --exclude '*.dSYM' --exclude src/Mosaic

MOSAIC_CFLAGS ?= -O0 -g
MOSAIC_COMMON_CFLAGS := \
    $(MOSAIC_CFLAGS) \
    -std=gnu89 \
    -fcommon \
    -Wno-everything \
    -DMOTIF \
    -DMOTIF1_2 \
    -DLINUX \
    -DXMOSAIC \
    -D_GNU_SOURCE \
    -D_DARWIN_C_SOURCE

MOSAIC_X11_CFLAGS := \
    -I$(abspath include) \
    -I$(abspath $(OUT)/upstream/include) \
    -I$(abspath include/libxt-build) \
    -I$(abspath $(MOSAIC_MOTIF_INCLUDE))

MOSAIC_X11_LIBS := \
    -L$(abspath $(OUT)) \
    -lXm \
    -lXext-compat \
    -lXmu-compat \
    -lXt-compat \
    -lXpm-compat \
    -lX11-compat

MOSAIC_LDFLAGS := -L$(abspath $(OUT)) $(call app_rpath_ldflags,)

MOSAIC_SYS_LIBS := -lm
ifeq ($(UNAME_S),Darwin)
  MOSAIC_SYS_LIBS += -liconv
endif

$(MOSAIC_SOURCE_STAMP): mk/mosaic.mk mk/app-template.mk
	$(Q)if [ -e $(MOSAIC_DIR) ] && [ ! -d $(MOSAIC_DIR)/.git ]; then \
	    echo "  GIT     $(MOSAIC_DIR) exists but is not a git checkout" >&2; \
	    exit 1; \
	fi
	$(call git_checkout_pin,$(MOSAIC_URL),$(MOSAIC_DIR),$(MOSAIC_REVISION),$(MOSAIC_CLONE_FLAGS))
	$(Q)printf '%s\n' '$(MOSAIC_REVISION)' > $@

$(MOSAIC_MOTIF_INCLUDE_STAMP): $(MOTIF_LIBXM) $(MOTIF_LIBMRM) mk/mosaic.mk mk/app-template.mk
	@mkdir -p $(@D)
	$(Q)if [ -L $(MOSAIC_MOTIF_INCLUDE)/Xm ]; then rm -f $(MOSAIC_MOTIF_INCLUDE)/Xm; fi
	$(Q)mkdir -p $(MOSAIC_MOTIF_INCLUDE)/Xm
	$(Q)find $(MOSAIC_MOTIF_INCLUDE)/Xm -type l -delete
	$(Q)for header in $(abspath $(MOTIF_SRC_DIR))/lib/Xm/*.h \
	    $(abspath $(MOTIF_BUILD_DIR))/lib/Xm/*.h; do \
	    ln -sf "$$header" "$(MOSAIC_MOTIF_INCLUDE)/Xm/$$(basename "$$header")"; \
	done
	$(Q)touch $@

.PHONY: mosaic check-smoke-mosaic check-differential-mosaic mosaic-clean
## Build NCSA Mosaic against libx11-compat, libXt-compat, and in-tree Motif
mosaic: $(MOSAIC_SOURCE_STAMP) $(MOSAIC_MOTIF_INCLUDE_STAMP) $(MOSAIC_PATCHES) $(PKGCONFIG_FILES) \
    $(TARGET) $(LIBXT_TARGET) $(LIBXPM_TARGET) $(XEXT_COMPAT_TARGET) \
    $(XMU_COMPAT_TARGET) $(MOTIF_LIBXM) $(MOTIF_LIBMRM)
	@mkdir -p $(MOSAIC_BUILD_DIR)
	$(call stage_work_tree,$(MOSAIC_DIR),$(MOSAIC_WORK_DIR),$(MOSAIC_TAR_EXCLUDES))
	$(call apply_patches,$(MOSAIC_WORK_DIR),$(MOSAIC_PATCHES))
	$(Q)touch $(MOSAIC_WORK_DIR)/config.h
	$(Q)printf '#!/bin/sh\nexec %s "$$@"\n' '$(CC)' \
	    > $(MOSAIC_WORK_DIR)/cc-shim
	$(Q)chmod +x $(MOSAIC_WORK_DIR)/cc-shim
	@echo "  MAKE    mosaic-ng"
	$(Q)$(motif_runtime_env) \
	    $(MAKE) -C $(MOSAIC_WORK_DIR) -f makefiles/Makefile.linux \
	        MAKEFLAGS= MFLAGS= \
	        CC='$(abspath $(MOSAIC_WORK_DIR))/cc-shim' \
	        RANLIB='ranlib' \
	        CFLAGS='$(MOSAIC_COMMON_CFLAGS)' \
	        sysconfigflags='-DMOTIF -DMOTIF1_2 -DLINUX' \
	        prereleaseflags='' \
	        customflags='$(MOSAIC_HOME_DEFINE)' \
	        xinc='$(MOSAIC_X11_CFLAGS)' \
	        xlibs='$(MOSAIC_X11_LIBS)' \
	        ldflags='$(MOSAIC_LDFLAGS)' \
	        pngflags='' \
	        pnglibs='' \
	        jpegflags='' \
	        jpeglibs='' \
	        krbflags='' \
	        krblibs='' \
	        syslibs='$(MOSAIC_SYS_LIBS)' \
	        default > $(MOSAIC_LOG) 2>&1 || { \
	            echo "  FAIL    see $(MOSAIC_LOG)" >&2; \
	            tail -40 $(MOSAIC_LOG) >&2; \
	            exit 1; \
	        }
ifeq ($(UNAME_S),Darwin)
	$(Q)test ! -x $(MOSAIC_BIN) || install_name_tool \
	    -change $(abspath $(OUT))/motif-install/lib/libXm.5.dylib \
	    @rpath/libXm.5.dylib $(MOSAIC_BIN)
endif

MOSAIC_DIFF_DISPLAY ?= 104
MOSAIC_DIFF_MAE_THRESHOLD ?= 0.16
MOSAIC_DIFF_CHANGED_THRESHOLD ?= 0.42
MOSAIC_DIFF_REPLAY ?= mosaic-differential.replay
$(eval $(call app_differential_defaults,MOSAIC,mosaic))

## Compare Mosaic screenshots for system libX11 vs libx11-compat. Set
## MOSAIC_DIFF_LOCAL=1 to run on the current host (used by the GitHub
## Actions differential workflow); otherwise the script SSHes to
## MOSAIC_DIFF_REMOTE.
check-differential-mosaic:
	$(call run_differential,MOSAIC,mosaic,MOSAIC_DIFF_REPLAY)

MOSAIC_SMOKE_GEOMETRY ?= 900x720+0+0
MOSAIC_SMOKE_REGION ?= 0,0,900,720

## Run replay-based local Mosaic smoke checks against libx11-compat
check-smoke-mosaic: $(UI_SMOKE_OUT_ROOT)/mosaic-home/.stamp \
    $(UI_SMOKE_OUT_ROOT)/mosaic-link/.stamp \
    $(UI_SMOKE_OUT_ROOT)/mosaic-url-edit/.stamp

# $(call mosaic_smoke,NAME,URL[,DELAY]): one scenario with its own disposable
# HOME, the app-defaults dir on the resource path, and URL as the start page.
# DELAY seconds separate a scenario from the previous Mosaic instance.
define mosaic_smoke
$(Q)rm -rf $(abspath $(UI_SMOKE_OUT_ROOT))/$(1)
$(Q)rm -rf $(abspath $(UI_SMOKE_OUT_ROOT))/$(1)-home
$(Q)mkdir -p $(abspath $(UI_SMOKE_OUT_ROOT))/$(1)-home
$(if $(3),$(Q)sleep $(3))
$(call ui_replay,$(1),$(abspath $(MOSAIC_BIN)),$(abspath $(MOSAIC_WORK_DIR)),$(MOSAIC_SMOKE_REGION),$(call mosaic_smoke_args,$(1),$(2)))
$(Q)touch $@
endef
mosaic_smoke_args = \
    --app-arg=-geometry --app-arg=$(MOSAIC_SMOKE_GEOMETRY) --app-arg $(2) \
    --render-stats $(abspath $(UI_SMOKE_OUT_ROOT))/$(1)/render-stats.tsv \
    $(UI_REPLAY_XVFB) \
    --env HOME=$(abspath $(UI_SMOKE_OUT_ROOT))/$(1)-home \
    $(call ui_lib_env,$(abspath $(OUT))) \
    --env XAPPLRESDIR=$(abspath $(MOSAIC_WORK_DIR)) \
    --env XFILESEARCHPATH=$(abspath $(MOSAIC_WORK_DIR))/%N:$(abspath $(MOSAIC_WORK_DIR))/%N.ad

$(UI_SMOKE_OUT_ROOT)/mosaic-home/.stamp: FORCE mosaic
	$(call mosaic_smoke,mosaic-home,$(MOSAIC_SMOKE_URL))

$(UI_SMOKE_OUT_ROOT)/mosaic-link/.stamp: FORCE mosaic \
    $(UI_SMOKE_OUT_ROOT)/mosaic-home/.stamp
	$(call mosaic_smoke,mosaic-link,$(MOSAIC_LINK_SMOKE_URL),2)

$(UI_SMOKE_OUT_ROOT)/mosaic-url-edit/.stamp: FORCE mosaic \
    $(UI_SMOKE_OUT_ROOT)/mosaic-home/.stamp
	$(call mosaic_smoke,mosaic-url-edit,$(MOSAIC_SMOKE_URL),2)

mosaic-clean:
	@echo "  CLEAN   mosaic"
	$(Q)rm -rf $(MOSAIC_BUILD_DIR)
