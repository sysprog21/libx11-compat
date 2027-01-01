OSIRIS_URL := https://centre.libranext.com/libranext/osiris.git
OSIRIS_REVISION ?= 18037370a0b4fd95d495bce83bfccc7c09650f98
OSIRIS_CLONE_FLAGS ?= --filter=blob:none --no-checkout
OSIRIS_SRC_DIR := $(OUT)/upstream/osiris
OSIRIS_SRC_STAMP := $(OSIRIS_SRC_DIR)/.source-stamp
OSIRIS_PATCHES := $(sort $(wildcard compat/osiris-patches/*.patch))
OSIRIS_PATCH_LIST_FILE := $(OUT)/upstream/.osiris-patch-list
$(shell mkdir -p $(dir $(OSIRIS_PATCH_LIST_FILE)); \
        new='$(sort $(notdir $(wildcard compat/osiris-patches/*.patch)))'; \
        old=$$(cat $(OSIRIS_PATCH_LIST_FILE) 2>/dev/null || true); \
        if [ "$$new" != "$$old" ]; then \
            printf '%s\n' "$$new" > $(OSIRIS_PATCH_LIST_FILE); \
        fi)

OSIRIS_BUILD_ROOT := $(OUT)/osiris
OSIRIS_BUILD_DIR := $(OSIRIS_BUILD_ROOT)/build
OSIRIS_CONFIG_STAMP := $(OSIRIS_BUILD_DIR)/.configure-stamp
OSIRIS_BUILD_STAMP := $(OSIRIS_BUILD_DIR)/.build-stamp
OSIRIS_LOG := $(abspath $(OSIRIS_BUILD_ROOT))/build.log
OSIRIS_MESON_LOG := $(abspath $(OSIRIS_BUILD_DIR))/meson-logs/meson-log.txt
OSIRIS_LIB := $(OSIRIS_BUILD_ROOT)/libosiris.so
ifeq ($(UNAME_S),Linux)
  OSIRIS_MT_LIB := $(OSIRIS_BUILD_ROOT)/libosiris-mt.so.2.4.4
  OSIRIS_MT_RUNTIME_LIB := $(OUT)/libosiris-mt.so.2.4.4
else
  OSIRIS_MT_LIB := $(OSIRIS_BUILD_ROOT)/libosiris-mt.2.4.4.dylib
  OSIRIS_MT_RUNTIME_LIB := $(OUT)/libosiris-mt.2.4.4.dylib
endif
OSIRIS_T1 := $(OUT)/examples/osiris/t1

OSIRIS_MESON ?= meson
OSIRIS_NINJA ?= ninja

OSIRIS_MESON_FLAGS := \
    --prefix=$(abspath $(OSIRIS_BUILD_ROOT))/install \
    -Dxft=disabled \
    -Dopengl=disabled \
    -Dsm=disabled \
    -Dmng=disabled \
    -Dgif=disabled \
    -Dexamples=enabled \
    -Dtutorial=enabled

OSIRIS_ENV = \
    PKG_CONFIG_PATH=$(abspath $(PKGCONFIG_DIR)) \
    DYLD_LIBRARY_PATH=$(abspath $(OUT))$${DYLD_LIBRARY_PATH:+:$$DYLD_LIBRARY_PATH} \
    LD_LIBRARY_PATH=$(abspath $(OUT))$${LD_LIBRARY_PATH:+:$$LD_LIBRARY_PATH}

OSIRIS_LDFLAGS := -L$(abspath $(OUT)) $(call app_rpath_ldflags,)
ifeq ($(UNAME_S),Darwin)
  OSIRIS_LDFLAGS += -lresolv
endif

.PHONY: osiris-fetch osiris-configure osiris check-demos-osiris check-smoke-osiris check-differential-osiris osiris-clean

$(OSIRIS_SRC_STAMP): mk/osiris.mk mk/app-template.mk $(OSIRIS_PATCHES) $(OSIRIS_PATCH_LIST_FILE)
	$(Q)if [ -e $(OSIRIS_SRC_DIR) ] && [ ! -d $(OSIRIS_SRC_DIR)/.git ]; then \
	    echo "  GIT     $(OSIRIS_SRC_DIR) exists but is not a git checkout" >&2; \
	    exit 1; \
	fi
	$(call git_checkout_pin,$(OSIRIS_URL),$(OSIRIS_SRC_DIR),$(OSIRIS_REVISION),$(OSIRIS_CLONE_FLAGS))
	$(call git_apply_patches,$(OSIRIS_SRC_DIR),$(OSIRIS_PATCHES))
	$(Q)touch $@

## Fetch and patch the pinned Osiris source tree
osiris-fetch: $(OSIRIS_SRC_STAMP)

$(OSIRIS_CONFIG_STAMP): mk/osiris.mk mk/app-template.mk $(OSIRIS_SRC_STAMP) $(PKGCONFIG_FILES) \
    $(TARGET) $(XEXT_COMPAT_TARGET) $(XMU_COMPAT_TARGET) $(ICE_COMPAT_TARGET) \
    $(SM_COMPAT_TARGET)
	@echo "  MESON   osiris"
	$(Q)rm -rf $(OSIRIS_BUILD_DIR)
	$(Q)mkdir -p $(OSIRIS_BUILD_ROOT)
	$(Q)$(OSIRIS_ENV) \
	    CPPFLAGS="-I$(abspath include) -I$(abspath $(OUT)/upstream/include)" \
	    LDFLAGS="$(OSIRIS_LDFLAGS)" \
	    $(OSIRIS_MESON) setup $(OSIRIS_BUILD_DIR) $(OSIRIS_SRC_DIR) \
	        $(OSIRIS_MESON_FLAGS) > $(OSIRIS_LOG) 2>&1 || { \
	            echo "  FAIL    see $(OSIRIS_LOG)" >&2; \
	            tail -40 $(OSIRIS_LOG) >&2; \
	            exit 1; \
	        }
	$(Q)! grep -E "Run-time dependency (xft|fontconfig|sm|ice|glu|gl|glx)" \
	    $(OSIRIS_MESON_LOG) >/dev/null || { \
	        echo "  FAIL    disabled Osiris dependency was probed" >&2; \
	        grep -E "Run-time dependency (xft|fontconfig|sm|ice|glu|gl|glx)" \
	            $(OSIRIS_MESON_LOG) >&2; \
	        exit 1; \
	    }
	$(Q)touch $@

## Configure Osiris against the compatibility stack
osiris-configure: $(OSIRIS_CONFIG_STAMP)

$(OSIRIS_BUILD_STAMP): mk/osiris.mk mk/app-template.mk $(OSIRIS_CONFIG_STAMP)
	@echo "  NINJA   osiris"
	$(Q)$(OSIRIS_ENV) $(OSIRIS_NINJA) -C $(OSIRIS_BUILD_DIR) > $(OSIRIS_LOG) 2>&1 || { \
	    echo "  FAIL    see $(OSIRIS_LOG)" >&2; \
	    tail -40 $(OSIRIS_LOG) >&2; \
	    exit 1; \
	}
	$(Q)mkdir -p $(dir $(OSIRIS_T1))
	$(Q)lib=$$(find $(OSIRIS_BUILD_DIR) -maxdepth 2 \
	    \( -name 'libosiris.so*' -o -name 'libosiris*.dylib' \) \
	    -type f | grep -v 'libosiris-mt' | sort | head -1); \
	    test -n "$$lib"; \
	    cp "$$lib" $(OSIRIS_LIB)
	$(Q)mtlib=$$(find $(OSIRIS_BUILD_DIR) -maxdepth 2 \
	    \( -name 'libosiris-mt.so*' -o -name 'libosiris-mt*.dylib' \) \
	    -type f | sort | head -1); \
	    test -z "$$mtlib" || { cp "$$mtlib" $(OSIRIS_MT_LIB); \
	        cp "$$mtlib" $(OSIRIS_MT_RUNTIME_LIB); }
	$(Q)t1=$$(find $(OSIRIS_BUILD_DIR) -path '*/tutorial/t1/t1' \
	    -type f -perm -111 | head -1); \
	    test -n "$$t1"; \
	    cp "$$t1" $(OSIRIS_T1)
	$(Q)touch $@

## Build Osiris tutorials and non-GL examples against libx11-compat
osiris: $(OSIRIS_BUILD_STAMP)

## Launch every built Osiris tutorial/example long enough to catch crashes
check-demos-osiris: osiris
	$(Q)scripts/validate-osiris-demos.sh \
	    $(abspath $(OSIRIS_BUILD_DIR)) \
	    $(abspath $(OSIRIS_SRC_DIR)) \
	    $(abspath $(OUT))

OSIRIS_SMOKE_REGION ?= 0,0,360,180
OSIRIS_DIFF_DISPLAY ?= 106
OSIRIS_DIFF_MAE_THRESHOLD ?= 0.16
OSIRIS_DIFF_CHANGED_THRESHOLD ?= 0.55
OSIRIS_DIFF_SCREENSHOT_REGION ?= $(OSIRIS_SMOKE_REGION)
OSIRIS_REFERENCE_SCREEN_DIR ?= $(abspath $(OUT))/osiris-reference-screens
$(eval $(call app_differential_defaults,OSIRIS,osiris))

osiris_t1_smoke_args = --app-arg=-geometry --app-arg=100x30+0+0 \
    --render-stats $(abspath $(UI_SMOKE_OUT_ROOT))/osiris-t1/render-stats.tsv \
    $(UI_REPLAY_XVFB) $(call ui_lib_env,$(abspath $(OUT)))

## Run replay-based local Osiris tutorial/t1 smoke checks
check-smoke-osiris: $(UI_SMOKE_OUT_ROOT)/osiris-t1/.stamp $(UI_SMOKE_OUT_ROOT)/osiris-designer-menu/.stamp

$(UI_SMOKE_OUT_ROOT)/osiris-t1/.stamp: FORCE osiris
	$(Q)rm -rf $(abspath $(UI_SMOKE_OUT_ROOT))/osiris-t1
	$(call ui_replay,osiris-t1,$(abspath $(OSIRIS_T1)),$(abspath tests/ui/fixtures/osiris),$(OSIRIS_SMOKE_REGION),$(osiris_t1_smoke_args))
	$(Q)touch $@

$(UI_SMOKE_OUT_ROOT)/osiris-designer-menu/.stamp: FORCE osiris
	$(Q)rm -rf $(abspath $(UI_SMOKE_OUT_ROOT))/osiris-designer-menu
	$(Q)$(PYTHON) scripts/run-ui-replay.py \
	    --name osiris-designer-menu \
	    --app $(abspath $(OSIRIS_BUILD_DIR))/designer \
	    --app-arg=-geometry --app-arg=940x740+0+0 \
	    --workdir $(abspath $(OSIRIS_SRC_DIR))/tools/designer/designer \
	    --replay tests/ui/replays/osiris-designer-menu.replay \
	    --out-root $(abspath $(UI_SMOKE_OUT_ROOT))/osiris-designer-menu \
	    --display $(UI_REPLAY_DISPLAY) \
	    --geometry $(UI_REPLAY_GEOMETRY) \
	    --screenshot-command $(UI_REPLAY_SCREENSHOT_COMMAND) \
	    $(UI_REPLAY_XVFB) \
	    $(call ui_lib_env,$(abspath $(OSIRIS_BUILD_DIR)):$(abspath $(OUT)))
	$(Q)touch $@

## Compare Osiris screenshots for system libX11 vs libx11-compat. Set
## OSIRIS_DIFF_LOCAL=1 to run on the current host (used by the GitHub
## Actions differential workflow); otherwise the script SSHes to
## OSIRIS_DIFF_REMOTE.
check-differential-osiris:
	$(call run_differential,OSIRIS,osiris,OSIRIS_DIFF_SCREENSHOT_REGION OSIRIS_REFERENCE_SCREEN_DIR)

osiris-clean:
	@echo "  CLEAN   osiris"
	$(Q)rm -rf $(OSIRIS_BUILD_ROOT)
