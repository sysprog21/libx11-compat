XNEDIT_URL := https://github.com/unixwork/xnedit
XNEDIT_REVISION := e8d3ceedf97fdd7931aa52e05174d7bf301e8711
XNEDIT_CLONE_FLAGS ?= --filter=blob:none --no-checkout
XNEDIT_SRC_DIR := $(OUT)/upstream/xnedit
XNEDIT_SOURCE_STAMP := $(XNEDIT_SRC_DIR)/.source-stamp
XNEDIT_PATCHES := $(sort $(wildcard compat/xnedit-patches/*.patch))

XNEDIT_BUILD_DIR := $(OUT)/xnedit
XNEDIT_WORK_DIR := $(XNEDIT_BUILD_DIR)/source
XNEDIT_BIN := $(XNEDIT_WORK_DIR)/source/xnedit
XNEDIT_LOG := $(abspath $(XNEDIT_BUILD_DIR))/build.log
XNEDIT_LIB_ALIASES := $(XNEDIT_BUILD_DIR)/lib-aliases
XNEDIT_LIB_ALIASES_STAMP := $(XNEDIT_LIB_ALIASES)/.stamp
XNEDIT_LIB_ALIAS_PAIRS := \
    libX11:libX11-compat.so \
    libXt:libXt-compat.so \
    libXext:libXext-compat.so \
    libXft:libXft-compat.so \
    libXrender:libX11-compat.so \
    libXm:libXm.so
XNEDIT_SYSROOT := $(XNEDIT_BUILD_DIR)/sysroot
XNEDIT_SYSROOT_STAMP := $(XNEDIT_SYSROOT)/.stamp

XNEDIT_RPATH_FLAGS :=
ifeq ($(UNAME_S),Linux)
  # --disable-new-dtags emits DT_RPATH rather than DT_RUNPATH. DT_RUNPATH is not
  # consulted when the loader resolves a dependency's own NEEDED entries, so with
  # the default new dtags the binary finds libXm/libXt/libX11 but not their
  # transitive deps (libXft-compat.so is NEEDED by libXm, not by xnedit), and the
  # bare binary fails to start without LD_LIBRARY_PATH. DT_RPATH is searched for
  # the whole dependency tree, so it resolves the transitive compat libs the way
  # macOS @rpath already does, letting ./xnedit run with no LD_LIBRARY_PATH.
  XNEDIT_RPATH_FLAGS += -Wl,--disable-new-dtags \
      -Wl,-rpath,$(abspath $(OUT)) \
      -Wl,-rpath,$(abspath $(XNEDIT_LIB_ALIASES)) \
      -Wl,-rpath-link,$(abspath $(OUT))
endif
ifeq ($(UNAME_S),Darwin)
  XNEDIT_RPATH_FLAGS += -Wl,-rpath,$(abspath $(OUT)) \
      -Wl,-rpath,$(abspath $(XNEDIT_LIB_ALIASES)) -liconv \
      -framework CoreFoundation
endif

XNEDIT_C_OPT_FLAGS := $(CFLAGS) $(CFLAGS_EXTRA) \
    -include stdlib.h -include sys/stat.h -I$(abspath $(XNEDIT_SYSROOT))
XNEDIT_LD_OPT_FLAGS := -L$(abspath $(XNEDIT_LIB_ALIASES)) \
    -L$(abspath $(OUT)) $(XNEDIT_RPATH_FLAGS)

$(XNEDIT_SOURCE_STAMP): mk/xnedit.mk mk/app-template.mk $(XNEDIT_PATCHES)
	$(call git_checkout_pin,$(XNEDIT_URL),$(XNEDIT_SRC_DIR),$(XNEDIT_REVISION),$(XNEDIT_CLONE_FLAGS))
	$(call git_apply_patches,$(XNEDIT_SRC_DIR),$(XNEDIT_PATCHES),--ignore-space-change --unidiff-zero)
	$(Q)touch $@

$(XNEDIT_SYSROOT_STAMP): $(LIBXT_TARGET) $(MOTIF_STAGE_STAMP) mk/xnedit.mk mk/app-template.mk
	@echo "  SYSROOT xnedit"
	$(Q)rm -rf $(XNEDIT_SYSROOT)
	$(call x11_header_sysroot,$(XNEDIT_SYSROOT),$(OUT)/upstream/include)
	$(call motif_header_sysroot,$(XNEDIT_SYSROOT),$(MOTIF_BUILD_DIR))
	$(Q)touch $@

$(XNEDIT_LIB_ALIASES_STAMP): $(TARGET) $(LIBXT_TARGET) $(XEXT_COMPAT_TARGET) \
    $(XFT_COMPAT_TARGET) $(MOTIF_STAGE_STAMP) mk/xnedit.mk mk/app-template.mk
	@mkdir -p $(XNEDIT_LIB_ALIASES)
	$(Q)rm -f $(XNEDIT_LIB_ALIASES)/libX*.so $(XNEDIT_LIB_ALIASES)/libX*.dylib \
	    $(XNEDIT_LIB_ALIASES)/libXm.so $(XNEDIT_LIB_ALIASES)/libXm.dylib \
	    $(XNEDIT_LIB_ALIASES)/libSDL2*.so
	$(call lib_alias_links,$(XNEDIT_LIB_ALIASES),$(XNEDIT_LIB_ALIAS_PAIRS))
	# The SDL2 shims are NEEDED by libX11-compat.so, which is loaded through the
	# libX11.so alias symlink above, so its RUNPATH=$$ORIGIN resolves to this
	# lib-aliases dir rather than $(OUT). Mirror the shims here too so DT_RPATH
	# handoff to the shim resolves without LD_LIBRARY_PATH. Guarded on existence:
	# the SDL3 backend links libSDL3 directly and ships no shim (also true on
	# macOS), so there is nothing to alias there.
	$(Q)set -e; for shim in libSDL2-x11compat.so libSDL2_ttf-x11compat.so; do \
	    if [ -e "$(abspath $(OUT))/$$shim" ]; then \
	        ln -sf "$(abspath $(OUT))/$$shim" "$(XNEDIT_LIB_ALIASES)/$$shim"; \
	    fi; \
	done
	$(Q)touch $@

.PHONY: xnedit xnedit-clean check-smoke-xnedit check-differential-xnedit
## Build unixwork/xnedit against the Motif + Xft compatibility stack
xnedit: $(XNEDIT_BIN)

$(XNEDIT_BIN): $(XNEDIT_SOURCE_STAMP) $(PKGCONFIG_FILES) \
    $(XNEDIT_SYSROOT_STAMP) $(XNEDIT_LIB_ALIASES_STAMP)
	@mkdir -p $(XNEDIT_BUILD_DIR)
	$(call stage_work_tree,$(XNEDIT_SRC_DIR),$(XNEDIT_WORK_DIR))
	@echo "  MAKE    xnedit"
	$(Q)env -u MAKEFLAGS -u MFLAGS \
	    PKG_CONFIG_PATH=$(abspath $(PKGCONFIG_DIR)) \
	    DYLD_LIBRARY_PATH=$(abspath $(OUT)):$(abspath $(XNEDIT_LIB_ALIASES))$${DYLD_LIBRARY_PATH:+:$$DYLD_LIBRARY_PATH} \
	    LD_LIBRARY_PATH=$(abspath $(OUT)):$(abspath $(XNEDIT_LIB_ALIASES))$${LD_LIBRARY_PATH:+:$$LD_LIBRARY_PATH} \
	    $(MAKE) -C $(XNEDIT_WORK_DIR) linux \
	        CC='$(CC)' \
	        C_OPT_FLAGS='$(XNEDIT_C_OPT_FLAGS)' \
	        LD_OPT_FLAGS='$(XNEDIT_LD_OPT_FLAGS)' \
	        $(call app_log,$(XNEDIT_LOG))

xnedit-clean:
	@echo "  CLEAN   xnedit"
	$(Q)rm -rf $(XNEDIT_BUILD_DIR)

XNEDIT_UI_LIB_PATH = $(abspath $(OUT)):$(abspath $(XNEDIT_LIB_ALIASES))$(if $(SDL_RUNTIME_LIBDIR),:$(SDL_RUNTIME_LIBDIR))
XNEDIT_SMOKE_GEOMETRY ?= 120x45+0+0

# Latency budgets are per OS and SDL backend: a baseline named
# xnedit-<scenario>-latency-<os>-<backend>.json is used when there is one, else
# the unkeyed file. The two spans a menu open must produce are required, and
# timing is advisory until comparable history says otherwise.
XNEDIT_BASELINE_KEY = $(shell uname -s | tr '[:upper:]' '[:lower:]')-$(SDL_BACKEND)
XNEDIT_LATENCY_ARGS ?= --require-span menu_open_ms --require-span scroll_settle_ms --advisory
XNEDIT_SMOKE_REGION ?= 0,0,900,650
XNEDIT_FIXTURE := $(abspath tests/ui/fixtures/xnedit-fixture.txt)

xnedit_ui_env = \
    $(call ui_lib_env,$(XNEDIT_UI_LIB_PATH)) \
    --env LIBX11_COMPAT_SCREEN_GEOMETRY=1280x1024 \
    --env XNEDIT_HOME=$(abspath $(@D))/home

## Run replay-based XNEdit smoke checks against libx11-compat
check-smoke-xnedit: $(UI_SMOKE_OUT_ROOT)/xnedit-startup/.stamp \
                    $(UI_SMOKE_OUT_ROOT)/xnedit-fixture/.stamp \
                    $(UI_SMOKE_OUT_ROOT)/xnedit-resize/.stamp \
                    $(UI_SMOKE_OUT_ROOT)/xnedit-resize-file-menu/.stamp \
                    $(UI_SMOKE_OUT_ROOT)/xnedit-file-menu/.stamp \
                    $(UI_SMOKE_OUT_ROOT)/xnedit-preferences-menu/.stamp \
                    $(UI_SMOKE_OUT_ROOT)/xnedit-text-fonts-dialog/.stamp \
                    $(UI_SMOKE_OUT_ROOT)/xnedit-typing/.stamp

# Every runner drives the same UI_REPLAY_DISPLAY and, under --xvfb, unlinks the
# shared /tmp/.X<display>-lock before starting its own Xvfb. Running them in
# parallel (make -j check-smoke-xnedit) makes them fight over that display and
# fail nondeterministically. GNU Make 3.81 has no per-target .NOTPARALLEL, so
# serialize the scenarios with an order-only chain: each stamp waits for the
# prior one without treating its timestamp as a rebuild trigger.
$(UI_SMOKE_OUT_ROOT)/xnedit-fixture/.stamp: | $(UI_SMOKE_OUT_ROOT)/xnedit-startup/.stamp
$(UI_SMOKE_OUT_ROOT)/xnedit-resize/.stamp: | $(UI_SMOKE_OUT_ROOT)/xnedit-fixture/.stamp
$(UI_SMOKE_OUT_ROOT)/xnedit-resize-file-menu/.stamp: | $(UI_SMOKE_OUT_ROOT)/xnedit-resize/.stamp
$(UI_SMOKE_OUT_ROOT)/xnedit-file-menu/.stamp: | $(UI_SMOKE_OUT_ROOT)/xnedit-resize-file-menu/.stamp
$(UI_SMOKE_OUT_ROOT)/xnedit-preferences-menu/.stamp: | $(UI_SMOKE_OUT_ROOT)/xnedit-file-menu/.stamp
$(UI_SMOKE_OUT_ROOT)/xnedit-text-fonts-dialog/.stamp: | $(UI_SMOKE_OUT_ROOT)/xnedit-preferences-menu/.stamp
$(UI_SMOKE_OUT_ROOT)/xnedit-typing/.stamp: | $(UI_SMOKE_OUT_ROOT)/xnedit-text-fonts-dialog/.stamp

# One smoke scenario is one run-ui-replay.py invocation that only varies by
# scenario name, an optional fixture app-arg, and an optional timeline latency
# pass. Factor the recipe into a macro so a new scenario is one call, not a
# copied 20-line block. Call with:
#   $1 scenario suffix (stamp dir and --name are xnedit-$1, replay is
#      tests/ui/replays/xnedit-$1.replay, latency baseline is
#      tests/ui/baselines/xnedit-$1-latency.json)
#   $2 extra order/build prerequisites (e.g. the fixture file), or empty
#   $3 extra app-arg lines (e.g. the fixture argument), or empty
#   $4 non-empty enables --timeline plus the mine-timeline-latency.py pass
define xnedit_smoke_target
$$(UI_SMOKE_OUT_ROOT)/xnedit-$(1)/.stamp: FORCE $$(XNEDIT_BIN) $(2)
	$$(Q)rm -rf $$(abspath $$(UI_SMOKE_OUT_ROOT))/xnedit-$(1)
	$$(Q)$$(PYTHON) scripts/run-ui-replay.py \
	    --name xnedit-$(1) \
	    --app $$(abspath $$(XNEDIT_BIN)) \
	    --app-arg=-svrname --app-arg=xnedit-$(1) \
	    --app-arg=-geometry --app-arg=$$(XNEDIT_SMOKE_GEOMETRY) \
	    $(3) \
	    --workdir $$(abspath $$(XNEDIT_WORK_DIR))/source \
	    --replay tests/ui/replays/xnedit-$(1).replay \
	    --out-root $$(abspath $$(UI_SMOKE_OUT_ROOT))/xnedit-$(1) \
	    --display $$(UI_REPLAY_DISPLAY) \
	    --geometry $$(UI_REPLAY_GEOMETRY) \
	    --screenshot-command $$(UI_REPLAY_SCREENSHOT_COMMAND) \
	    --screenshot-region $$(XNEDIT_SMOKE_REGION) \
	    --in-process-snapshots \
	    $(if $(4),--timeline --sample-rss --render-counters $$(abspath $$(UI_SMOKE_OUT_ROOT))/xnedit-$(1)/render-counters.json) \
	    $$(UI_REPLAY_XVFB) \
	    $$(xnedit_ui_env)
$(if $(4),	$$(Q)$$(PYTHON) scripts/mine-timeline-latency.py \
	    $$(abspath $$(UI_SMOKE_OUT_ROOT))/xnedit-$(1)/timeline.jsonl \
	    --out $$(abspath $$(UI_SMOKE_OUT_ROOT))/xnedit-$(1)/latency.json \
	    --baseline $$(or $$(wildcard tests/ui/baselines/xnedit-$(1)-latency-$$(XNEDIT_BASELINE_KEY).json),tests/ui/baselines/xnedit-$(1)-latency.json) \
	    $$(XNEDIT_LATENCY_ARGS))
	$$(Q)touch $$@
endef

$(eval $(call xnedit_smoke_target,startup))
$(eval $(call xnedit_smoke_target,fixture,$(XNEDIT_FIXTURE),--app-arg=$(XNEDIT_FIXTURE)))
$(eval $(call xnedit_smoke_target,resize,$(XNEDIT_FIXTURE),--app-arg=$(XNEDIT_FIXTURE)))
$(eval $(call xnedit_smoke_target,resize-file-menu,$(XNEDIT_FIXTURE),--app-arg=$(XNEDIT_FIXTURE)))
$(eval $(call xnedit_smoke_target,file-menu,,,timeline))
$(eval $(call xnedit_smoke_target,preferences-menu,,,timeline))
$(eval $(call xnedit_smoke_target,text-fonts-dialog))
$(eval $(call xnedit_smoke_target,typing))

XNEDIT_DIFF_DISPLAY ?= 112
XNEDIT_DIFF_MAE_THRESHOLD ?= 0.18
XNEDIT_DIFF_CHANGED_THRESHOLD ?= 0.46
XNEDIT_DIFF_SCREENSHOT_REGION ?= $(XNEDIT_SMOKE_REGION)
$(eval $(call app_differential_defaults,XNEDIT,xnedit))

## Compare XNEdit screenshots for system libX11 vs libx11-compat.
check-differential-xnedit:
	$(call run_differential,XNEDIT,xnedit,XNEDIT_DIFF_SCREENSHOT_REGION)
