# Shared steps for the third-party application fragments (mk/xfig.mk,
# mk/xnedit.mk, mk/grace.mk, ...). Every app fetches a pinned source, stages a
# private work tree, links a header sysroot and a soname farm that point the
# canonical X library names at the compat builds, configures, builds, and runs
# smoke and differential checks. The mechanics of those steps live here once;
# an app fragment keeps only its own data (URL and pin, configure flags, alias
# list, smoke scenarios, thresholds) and the steps that are genuinely its own.
#
# Recipe macros are used from a recipe line as $(call name,args); each expands
# to one or more ordinary recipe lines, so make -n and V=1 show the final shell
# text. app_differential_defaults is the one variable template and must go
# through $(eval ...). Nothing here defines a target, so including this file
# changes no build on its own.

# Quiet git unless V=1.
ifeq ($(V),1)
  GIT_Q :=
else
  GIT_Q := --quiet
endif

# Download cache shared by every tarball-based app fragment. With the default
# OUT it is also the cache scripts/sync-upstream-headers.py keeps its xorg
# tarballs in (that script always uses build/upstream/.cache).
UPSTREAM_CACHE_DIR := $(OUT)/upstream/.cache

$(UPSTREAM_CACHE_DIR):
	@mkdir -p $@

# $(call fetch_tarball,URL,SHA256)
# Download URL to $@ and verify it. Mirrors such as the SourceForge redirect
# intermittently serve HTTP 500, so retry; the checksum still rejects a
# truncated or corrupt download, and the .tmp name keeps a failed fetch from
# leaving a target that looks current. Use with an order-only
# | $(UPSTREAM_CACHE_DIR) prerequisite.
# --retry-all-errors needs curl 7.71; older hosts fall back to plain --retry.
# Probed on first use and cached, so parsing alone runs no curl.
CURL_RETRY_ALL = $(eval CURL_RETRY_ALL := $(shell { curl --help all; curl --help; } 2>/dev/null | grep -q -- --retry-all-errors && echo --retry-all-errors))$(CURL_RETRY_ALL)
define fetch_tarball
@echo "  FETCH   $(1)"
$(Q)curl -fsSL --retry 5 --retry-delay 3 $(CURL_RETRY_ALL) --max-time 600 \
    -o $@.tmp $(1)
$(Q)echo "$(2)  $@.tmp" | shasum -a 256 -c -
$(Q)mv $@.tmp $@
endef

# $(call fetch_mirrors,SHA256,LOCAL_VAR,URLS,WHAT,CURL_FLAGS)
# Fetch $@ from the first of URLS whose download matches SHA256, or, when the
# variable named LOCAL_VAR is set, copy the file it names instead (offline and
# air-gapped builds). Every source is digest-checked and the rule fails closed:
# nothing is installed unless the bytes are exactly the pinned ones. WHAT names
# the artifact in the all-mirrors-failed message.
define fetch_mirrors
@set -f; sha=$(1); \
digest() { (sha256sum "$$1" 2>/dev/null || shasum -a 256 "$$1") | cut -d' ' -f1; }; \
if [ -n "$($(2))" ]; then \
    echo "  COPY    $(notdir $($(2)))"; \
    cp "$($(2))" "$@.tmp" || exit 1; \
    got=`digest "$@.tmp"`; \
    if [ "$$got" != "$$sha" ]; then \
        echo "$(2) sha256 mismatch: got $$got want $$sha" >&2; \
        rm -f "$@.tmp"; exit 1; \
    fi; \
else \
    ok=0; \
    for url in $(3); do \
        echo "  FETCH   $$url"; \
        curl $(5) -o "$@.tmp" "$$url" || continue; \
        got=`digest "$@.tmp"`; \
        if [ "$$got" = "$$sha" ]; then ok=1; break; fi; \
        echo "  ...digest mismatch from this mirror, trying next" >&2; \
    done; \
    if [ "$$ok" != 1 ]; then \
        echo "no $(4) mirror returned the expected digest $$sha" >&2; \
        rm -f "$@.tmp"; exit 1; \
    fi; \
fi
@mv "$@.tmp" "$@"
endef

# $(call extract_tarball,TARBALL,DIR)
# Replace DIR with a fresh extraction of TARBALL, whose top-level directory
# must be DIR's basename. tar detects the compression on its own.
define extract_tarball
@echo "  EXTRACT $(notdir $(2))"
$(Q)rm -rf $(2)
$(Q)mkdir -p $(dir $(2))
$(Q)tar -xf $(1) -C $(dir $(2))
endef

# $(call git_checkout_pin,URL,DIR,REVISION,CLONE_FLAGS)
# Clone URL into DIR once, then force DIR to exactly REVISION with no stray
# files. The origin is reset to URL and the pinned sha is fetched first because
# a reused clone may predate a moved repository or a newly bumped pin; servers
# that refuse a bare-sha fetch fall back to a full fetch, and the checkout still
# names REVISION so an unreachable pin fails loudly instead of building upstream
# HEAD.
define git_checkout_pin
@echo "  GIT     $(1)"
$(Q)mkdir -p $(dir $(2))
$(Q)test -d $(2)/.git || \
    git clone $(GIT_Q) $(4) $(1) $(2)
$(Q)cd $(2) && git remote set-url origin $(1) && \
    { git fetch $(GIT_Q) origin $(3) || \
    git fetch $(GIT_Q) origin; }
$(Q)cd $(2) && \
    git checkout -f $(GIT_Q) --detach $(3) && \
    git reset --hard $(GIT_Q) $(3) >/dev/null && \
    git clean $(GIT_Q) -ffdx >/dev/null
endef

# $(call git_apply_patches,DIR,PATCHES,GIT_APPLY_FLAGS)
# Apply each patch to the git checkout DIR. A patch that is already applied
# (its reverse applies cleanly) is skipped, so re-running a fetch stamp over a
# patched tree is safe; anything else fails the build.
define git_apply_patches
$(Q)set -e; for patch in $(abspath $(2)); do \
    cd $(abspath $(1)); \
    if git apply $(3) --check "$$patch"; then \
        git apply $(3) "$$patch"; \
    elif git apply $(3) --reverse --check "$$patch"; then \
        :; \
    else \
        echo "  PATCH   failed $$patch" >&2; exit 1; \
    fi; \
done
endef

# $(call stage_work_tree,SRC,DST,TAR_FLAGS)
# Replace DST with a copy of SRC so a build never dirties the pristine
# checkout. TAR_FLAGS carries optional --exclude patterns. The copy goes
# through a temporary tarball rather than a tar | tar pipe: a pipe reports only
# the reader's status, so a source-side failure (a partial copy) would pass
# unnoticed, while separate recipe lines fail the build on either side.
define stage_work_tree
$(Q)rm -rf $(2)
$(Q)mkdir -p $(2)
$(Q)tar $(3) -cf $(2).stage.tar -C $(1) .
$(Q)tar -xf $(2).stage.tar -C $(2)
$(Q)rm -f $(2).stage.tar
endef

# $(call apply_patches,DIR,PATCHES,PATCH_FLAGS)
# Apply each patch to the plain (non-git) tree DIR with patch -p1.
define apply_patches
$(Q)set -e; for patch in $(2); do \
    patch $(3) -d $(1) -p1 < "$$patch"; \
done
endef

# $(call x11_header_sysroot,SYSROOT,UPSTREAM_INCLUDE)
# Populate SYSROOT/X11 so <X11/...> resolves to the compat headers: every
# staged upstream header, the extensions directory merged from upstream and
# include/, then each include/X11 header upstream does not ship. Apps whose
# build systems only take one include root (or probe a fixed X11 layout)
# point it at SYSROOT.
define x11_header_sysroot
$(Q)mkdir -p $(1)/X11/extensions
$(Q)for e in $(abspath $(2))/X11/*; do \
    b=$$(basename "$$e"); \
    [ "$$b" = extensions ] && continue; \
    ln -sf "$$e" "$(1)/X11/$$b"; \
done
$(Q)for e in $(abspath $(2))/X11/extensions/* \
             $(abspath include)/X11/extensions/*; do \
    ln -sf "$$e" "$(1)/X11/extensions/$$(basename "$$e")"; \
done
$(Q)for e in $(abspath include)/X11/*; do \
    b=$$(basename "$$e"); \
    [ -e "$(1)/X11/$$b" ] || \
        ln -sf "$$e" "$(1)/X11/$$b"; \
done
endef

# $(call motif_header_sysroot,SYSROOT,MOTIF_BUILD_DIR)
# Link every Motif public header, hand-written and generated, into SYSROOT/Xm.
define motif_header_sysroot
$(Q)mkdir -p $(1)/Xm
$(Q)for h in $(abspath $(MOTIF_SRC_DIR))/lib/Xm/*.h \
             $(abspath $(2))/lib/Xm/*.h; do \
    ln -sf "$$h" "$(1)/Xm/$$(basename "$$h")"; \
done
endef

# $(call lib_alias_links,DIR,NAME:TARGET ...)
# Soname farm: link DIR/NAME.so (and DIR/NAME.dylib on Darwin, which ld64
# prefers for -lNAME) to $(OUT)/TARGET, so an app whose build hardcodes -lX11,
# -lXt, -lXm, ... links the compat libraries. The farm goes first on -L and on
# the rpath (see app_rpath_ldflags) so no host copy is ever picked up.
define lib_alias_links
$(Q)set -e; for pair in $(2); do \
    alias="$${pair%%:*}"; target="$${pair##*:}"; \
    ln -sf "$(abspath $(OUT))/$$target" "$(1)/$$alias.so"; \
    $(if $(filter Darwin,$(UNAME_S)),ln -sf "$(abspath $(OUT))/$$target" "$(1)/$$alias.dylib";) \
done
endef

# $(call app_rpath_ldflags[,LIB_ALIASES])
# Runtime search path for an app binary: $(OUT), then the app's soname farm
# when it has one. The binary's NEEDED list carries the canonical names the
# linker saw (libXt.so, libXm.so, ...), which only resolve through the farm's
# symlinks, so both directories are needed. ELF also gets -rpath-link so the
# link step resolves the compat libraries' own transitive NEEDED entries.
# Other hosts get nothing.
app_rpath_ldflags = $(strip \
    $(if $(filter Linux Darwin,$(UNAME_S)),-Wl$(comma)-rpath$(comma)$(abspath $(OUT)) \
        $(if $(1),-Wl$(comma)-rpath$(comma)$(abspath $(1)))) \
    $(if $(filter Linux,$(UNAME_S)),-Wl$(comma)-rpath-link$(comma)$(abspath $(OUT))))

# $(call app_log,LOG)
# Append to a command that should run quietly: its output goes to LOG and a
# failure prints the log's tail. Example: $(MAKE) -C dir $(call app_log,$(X_LOG))
app_log = >> $(1) 2>&1 || { echo "  FAIL    see $(1)" >&2; tail -60 $(1) >&2; exit 1; }

# $(call ui_lib_env,DIRS)
# run-ui-replay.py arguments putting the colon list DIRS ahead of the caller's
# loader path, for both the Darwin and the ELF loader.
ui_lib_env = \
    --env DYLD_LIBRARY_PATH=$(1)$${DYLD_LIBRARY_PATH:+:$$DYLD_LIBRARY_PATH} \
    --env LD_LIBRARY_PATH=$(1)$${LD_LIBRARY_PATH:+:$$LD_LIBRARY_PATH}

# $(call ui_replay,NAME,APP,WORKDIR,REGION,ARGS[,REPLAY])
# One replay-based smoke scenario on the shared replay display: start APP in
# WORKDIR, drive it with tests/ui/replays/REPLAY.replay (REPLAY defaults to
# NAME), capture REGION, and write the results to $(UI_SMOKE_OUT_ROOT)/NAME.
# ARGS carries what varies per app: --app-arg flags, --env settings, and
# --offscreen or $(UI_REPLAY_XVFB). Keep ARGS in a variable rather than
# spelling it inline, so the call stays on one line.
define ui_replay
$(Q)$(PYTHON) scripts/run-ui-replay.py \
    --name $(1) \
    --app $(2) \
    --workdir $(3) \
    --replay tests/ui/replays/$(or $(6),$(1)).replay \
    --out-root $(abspath $(UI_SMOKE_OUT_ROOT))/$(1) \
    --display $(UI_REPLAY_DISPLAY) \
    --geometry $(UI_REPLAY_GEOMETRY) \
    --screenshot-command $(UI_REPLAY_SCREENSHOT_COMMAND) \
    --screenshot-region $(4) \
    --in-process-snapshots \
    $(5)
endef

# Screenshot differential: build the app against the system libX11 and against
# libx11-compat, capture both, compare. An app fragment sets its own display
# number, thresholds and capture knobs with ?=, then
#
#   $(eval $(call app_differential_defaults,PREFIX,STEM))
#   ## help text
#   check-differential-foo:
#   	$(call run_differential,PREFIX,STEM,EXTRA_VARS[,SCRIPT_ARGS])
#
# STEM names scripts/run-STEM-differential-tests.py, the remote scratch
# directory and $(OUT)/STEM-differential. EXTRA_VARS lists the app's own
# variables (capture region, replay, duration) passed to the script verbatim;
# SCRIPT_ARGS are extra command-line arguments for it.
# PREFIX_DIFF_LOCAL=1 runs the pipeline on this host (the CI path); otherwise
# the script SSHes to PREFIX_DIFF_REMOTE. Every knob stays overridable from the
# command line or the environment.
define app_differential_defaults
$(1)_DIFF_REMOTE ?= node11
$(1)_DIFF_REMOTE_ROOT ?= /tmp/libx11-compat-$(2)-differential
$(1)_DIFF_JOBS ?= 1
$(1)_DIFF_INSTALL_DEPS ?= 0
$(1)_DIFF_LOCAL ?= 0
$(1)_DIFF_GEOMETRY ?= 1280x1024x24
$(1)_DIFF_TOP ?= 12
$(1)_DIFF_COMPARE_LOCATION ?= $$(if $$(filter 1 yes true,$$($(1)_DIFF_LOCAL)),local,remote)
$(1)_DIFF_OUT_ROOT ?= $$(OUT)/$(2)-differential
endef

differential_knobs := REMOTE REMOTE_ROOT DISPLAY JOBS MAE_THRESHOLD \
    CHANGED_THRESHOLD GEOMETRY TOP COMPARE_LOCATION

define run_differential
$(Q)$(foreach k,$(differential_knobs),$(1)_DIFF_$(k)='$($(1)_DIFF_$(k))') \
    $(1)_DIFF_OUT_ROOT='$(abspath $($(1)_DIFF_OUT_ROOT))' \
    $(foreach v,$(3),$(v)='$($(v))') \
    $(PYTHON) scripts/run-$(2)-differential-tests.py $(4) \
    $(if $(filter 1 yes true,$($(1)_DIFF_INSTALL_DEPS)),--install-deps) \
    $(if $(filter 1 yes true,$($(1)_DIFF_LOCAL)),--local)
endef
