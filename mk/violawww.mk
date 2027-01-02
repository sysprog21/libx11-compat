VIOLAWWW_URL := https://github.com/bolknote/violawww
VIOLAWWW_REVISION ?= 9d2a4f8c3c26ad02196e87b1b4e2588946725e0f
VIOLAWWW_CLONE_FLAGS ?= --filter=blob:none --no-checkout
VIOLAWWW_DIR := $(OUT)/upstream/violawww-src
VIOLAWWW_SOURCE_STAMP := $(VIOLAWWW_DIR)/.source-stamp
VIOLAWWW_BUILD_DIR := $(OUT)/violawww
VIOLAWWW_WORK_DIR := $(VIOLAWWW_BUILD_DIR)/source
VIOLAWWW_VW := $(VIOLAWWW_WORK_DIR)/src/vw/vw
VIOLAWWW_VIOLA := $(VIOLAWWW_WORK_DIR)/src/viola/viola
VIOLAWWW_MOTIF_PREFIX := $(VIOLAWWW_BUILD_DIR)/motif-prefix
VIOLAWWW_MOTIF_INCLUDE := $(VIOLAWWW_MOTIF_PREFIX)/include
VIOLAWWW_MOTIF_INCLUDE_STAMP := $(VIOLAWWW_MOTIF_INCLUDE)/.stamp
VIOLAWWW_LOG := $(abspath $(VIOLAWWW_BUILD_DIR))/build.log
VIOLAWWW_PATCHES := $(sort $(wildcard compat/violawww-patches/*.patch))

VIOLAWWW_PLATFORM_CFLAGS :=
ifeq ($(UNAME_S),Darwin)
  VIOLAWWW_PLATFORM_CFLAGS += -DVIOLA_DARWIN
endif
ifeq ($(UNAME_S),Linux)
  VIOLAWWW_PLATFORM_CFLAGS += -DVIOLA_LINUX
endif

VIOLAWWW_CFLAGS ?= -O0 -g
VIOLAWWW_COMMON_CFLAGS := \
    $(VIOLAWWW_CFLAGS) \
    -std=gnu17 \
    -funsigned-char \
    -DVIOLA_LIBX11_COMPAT \
    $(VIOLAWWW_PLATFORM_CFLAGS) \
    -DNO_ALLOCA \
    -Wno-everything

VIOLAWWW_X11_CFLAGS := \
    -I$(abspath include) \
    -I$(abspath $(OUT)/upstream/include) \
    -I$(abspath include/libxt-build)

VIOLAWWW_X11_LIBS := \
    -L$(abspath $(OUT)) \
    -lXext-compat \
    -lXmu-compat \
    -lXt-compat \
    -lXpm-compat \
    -lX11-compat

VIOLAWWW_LDFLAGS := -L$(abspath $(OUT)) $(call app_rpath_ldflags,)

VIOLAWWW_LIBS := \
    -lXm \
    $(VIOLAWWW_X11_LIBS) \
    -lm
ifeq ($(UNAME_S),Darwin)
  VIOLAWWW_LIBS += -liconv -framework AudioToolbox -framework CoreFoundation
endif

# Skip VCS metadata and any stale build products a reused checkout carries.
VIOLAWWW_TAR_EXCLUDES := --exclude .git --exclude '*.o' --exclude '*.d' \
    --exclude '*.a' --exclude '*.dSYM' --exclude src/vw/vw \
    --exclude src/viola/viola --exclude vplot_dir/vplot

$(VIOLAWWW_SOURCE_STAMP): mk/violawww.mk mk/app-template.mk
	$(Q)if [ -e $(VIOLAWWW_DIR) ] && [ ! -d $(VIOLAWWW_DIR)/.git ]; then \
	    echo "  GIT     $(VIOLAWWW_DIR) exists but is not a git checkout" >&2; \
	    exit 1; \
	fi
	$(call git_checkout_pin,$(VIOLAWWW_URL),$(VIOLAWWW_DIR),$(VIOLAWWW_REVISION),$(VIOLAWWW_CLONE_FLAGS))
	$(Q)printf '%s\n' '$(VIOLAWWW_REVISION)' > $@

$(VIOLAWWW_MOTIF_INCLUDE_STAMP): $(MOTIF_LIBXM) $(MOTIF_LIBMRM) mk/violawww.mk mk/app-template.mk
	@mkdir -p $(@D)
	$(Q)if [ -L $(VIOLAWWW_MOTIF_INCLUDE)/Xm ]; then rm -f $(VIOLAWWW_MOTIF_INCLUDE)/Xm; fi
	$(Q)mkdir -p $(VIOLAWWW_MOTIF_INCLUDE)/Xm
	$(Q)find $(VIOLAWWW_MOTIF_INCLUDE)/Xm -type l -delete
	$(Q)for header in $(abspath $(MOTIF_SRC_DIR))/lib/Xm/*.h \
	    $(abspath $(MOTIF_BUILD_DIR))/lib/Xm/*.h; do \
	    ln -sf "$$header" "$(VIOLAWWW_MOTIF_INCLUDE)/Xm/$$(basename "$$header")"; \
	done
	$(Q)touch $@

.PHONY: violawww check-differential-violawww check-smoke-violawww check-smoke violawww-clean
## Build ViolaWWW against libx11-compat, libXt-compat, libXpm-compat, and in-tree Motif
violawww: $(VIOLAWWW_SOURCE_STAMP) $(VIOLAWWW_MOTIF_INCLUDE_STAMP) $(PKGCONFIG_FILES) \
    $(TARGET) $(LIBXT_TARGET) $(LIBXPM_TARGET) $(XEXT_COMPAT_TARGET) \
    $(XMU_COMPAT_TARGET) $(MOTIF_LIBXM) $(MOTIF_LIBMRM)
	@mkdir -p $(VIOLAWWW_BUILD_DIR)
	$(call stage_work_tree,$(VIOLAWWW_DIR),$(VIOLAWWW_WORK_DIR),$(VIOLAWWW_TAR_EXCLUDES))
	$(call apply_patches,$(VIOLAWWW_WORK_DIR),$(VIOLAWWW_PATCHES))
	@echo "  MAKE    violawww"
	$(Q)$(motif_runtime_env) \
	    PKG_CONFIG_PATH=$(abspath $(PKGCONFIG_DIR)) \
	    $(MAKE) -C $(VIOLAWWW_WORK_DIR) \
	        CC='$(CC)' \
	        PKG_CONFIG='$(PKG_CONFIG)' \
	        OPENMOTIF_PREFIX='$(abspath $(VIOLAWWW_MOTIF_PREFIX))' \
	        CFLAGS='$(VIOLAWWW_COMMON_CFLAGS)' \
	        CFLAGS_LIBS='$(VIOLAWWW_COMMON_CFLAGS)' \
	        X11_CFLAGS='$(VIOLAWWW_X11_CFLAGS)' \
	        X11_LIBS='$(VIOLAWWW_X11_LIBS)' \
	        LDFLAGS='$(VIOLAWWW_LDFLAGS)' \
	        LIBS='$(VIOLAWWW_LIBS)' \
	        all > $(VIOLAWWW_LOG) 2>&1 || { \
	            echo "  FAIL    see $(VIOLAWWW_LOG)" >&2; \
	            tail -40 $(VIOLAWWW_LOG) >&2; \
	            exit 1; \
	        }
ifeq ($(UNAME_S),Darwin)
	$(Q)for bin in $(VIOLAWWW_VW) $(VIOLAWWW_VIOLA); do \
	    test ! -x "$$bin" || install_name_tool \
	        -change $(abspath $(OUT))/motif-install/lib/libXm.5.dylib \
	        @rpath/libXm.5.dylib "$$bin"; \
	done
endif

VIOLAWWW_DIFF_DISPLAY ?= 102
VIOLAWWW_DIFF_MAE_THRESHOLD ?= 0.12
VIOLAWWW_DIFF_CHANGED_THRESHOLD ?= 0.35
VIOLAWWW_SMOKE_DEPS ?= violawww
$(eval $(call app_differential_defaults,VIOLAWWW,violawww))

## Compare ViolaWWW screenshots for system libX11 vs libx11-compat. Set
## VIOLAWWW_DIFF_LOCAL=1 to run the pipeline on the current host (used
## by the GitHub Actions differential workflow); otherwise the script
## SSHes to VIOLAWWW_DIFF_REMOTE.
check-differential-violawww:
	$(call run_differential,VIOLAWWW,violawww)

# Pin vw's window at a known origin/size so screenshot crops capture
# the X client's pixels instead of whatever the host desktop happens to
# show. Xt parses -geometry WxH+X+Y itself, so this works without any
# WM cooperation.
VIOLAWWW_SMOKE_GEOMETRY ?= 800x720+0+0
VIOLAWWW_SMOKE_REGION   ?= 0,0,800,720
VIOLAWWW_HELP_SMOKE_REGION ?= 0,0,1024,720

## Run replay-based local ViolaWWW smoke checks against libx11-compat
## (scroll + Help-menu popup). Stamp-prereq pattern matches check-smoke-motif
## in mk/motif.mk so each replay runs even when its output directory already
## exists from a previous invocation (FORCE makes the stamp always rebuild).
check-smoke-violawww: $(UI_SMOKE_OUT_ROOT)/violawww-scroll/.stamp \
                     $(UI_SMOKE_OUT_ROOT)/violawww-help/.stamp

VIOLAWWW_SMOKE_PAGE := file:$(abspath tests/ui/fixtures/violawww-scroll.html)
# The render-stats caps of a scenario are tests/ui/baselines/$(scenario)-render-
# stats.json, or the same name in VIOLAWWW_RENDER_BUDGET_DIR. An entry is named
# by the OS, SDL backend and present path it was measured on; a run on another
# is reported and passes. With no file in the default directory the run is not
# budgeted; a file missing from a directory you name is an error.
VIOLAWWW_RENDER_BUDGET_DIR ?= tests/ui/baselines
violawww_render_budget = $(if $(wildcard $(VIOLAWWW_RENDER_BUDGET_DIR)/$(1)-render-stats.json),--render-stats-budget $(abspath $(VIOLAWWW_RENDER_BUDGET_DIR))/$(1)-render-stats.json --render-stats-key $(UI_BASELINE_KEY),$(if $(filter-out tests/ui/baselines,$(VIOLAWWW_RENDER_BUDGET_DIR)),$(error no $(1)-render-stats.json in VIOLAWWW_RENDER_BUDGET_DIR=$(VIOLAWWW_RENDER_BUDGET_DIR); a path with spaces is not supported)))

violawww_smoke_args = \
    --app-arg=-geometry --app-arg=$(VIOLAWWW_SMOKE_GEOMETRY) \
    --app-arg $(VIOLAWWW_SMOKE_PAGE) \
    --render-stats $(abspath $(UI_SMOKE_OUT_ROOT))/$(1)/render-stats.tsv \
    $(call violawww_render_budget,$(1)) \
    $(UI_REPLAY_XVFB) \
    $(call ui_lib_env,$(abspath $(OUT))) \
    --env WWW_HOME=$(VIOLAWWW_SMOKE_PAGE)

$(UI_SMOKE_OUT_ROOT)/violawww-scroll/.stamp: FORCE $(VIOLAWWW_SMOKE_DEPS)
	$(call ui_replay,violawww-scroll,$(abspath $(VIOLAWWW_VW)),$(abspath $(VIOLAWWW_WORK_DIR)),$(VIOLAWWW_SMOKE_REGION),$(call violawww_smoke_args,violawww-scroll))
	$(Q)touch $@

$(UI_SMOKE_OUT_ROOT)/violawww-help/.stamp: FORCE $(VIOLAWWW_SMOKE_DEPS)
	$(call ui_replay,violawww-help,$(abspath $(VIOLAWWW_VW)),$(abspath $(VIOLAWWW_WORK_DIR)),$(VIOLAWWW_HELP_SMOKE_REGION),$(call violawww_smoke_args,violawww-help))
	$(Q)touch $@

## Run local replay-only UI smoke checks that do not require a remote host
check-smoke: check-smoke-violawww check-smoke-motif

violawww-clean:
	@echo "  CLEAN   violawww"
	$(Q)rm -rf $(VIOLAWWW_BUILD_DIR)
