XCIRCUIT_URL := https://github.com/RTimothyEdwards/XCircuit
XCIRCUIT_REVISION := 30032514f600e5c2901479cf455fcb2952f0278f
XCIRCUIT_CLONE_FLAGS ?= --filter=blob:none --no-checkout
XCIRCUIT_SRC_DIR := $(OUT)/upstream/xcircuit-src
XCIRCUIT_SOURCE_STAMP := $(XCIRCUIT_SRC_DIR)/.source-stamp
XCIRCUIT_PATCHES := $(sort $(wildcard compat/xcircuit-patches/*.patch))

XCIRCUIT_BUILD_DIR := $(OUT)/xcircuit
XCIRCUIT_WORK_DIR := $(XCIRCUIT_BUILD_DIR)/source
XCIRCUIT_BIN := $(XCIRCUIT_WORK_DIR)/xcircuit
XCIRCUIT_LOG := $(abspath $(XCIRCUIT_BUILD_DIR))/build.log
XCIRCUIT_LIB_ALIASES := $(XCIRCUIT_BUILD_DIR)/lib-aliases
XCIRCUIT_LIB_ALIASES_STAMP := $(XCIRCUIT_LIB_ALIASES)/.stamp
XCIRCUIT_LIB_ALIAS_PAIRS := \
    libX11:libX11-compat.so \
    libXt:libXt-compat.so \
    libXpm:libXpm-compat.so \
    libICE:libICE-compat.so \
    libSM:libSM-compat.so

XCIRCUIT_RPATH_FLAGS :=
ifeq ($(UNAME_S),Linux)
  XCIRCUIT_RPATH_FLAGS += -Wl,-rpath,$(abspath $(OUT)) \
      -Wl,-rpath,$(abspath $(XCIRCUIT_LIB_ALIASES)) \
      -Wl,-rpath,$(abspath $(TCLTK_LIBDIR)) \
      -Wl,-rpath-link,$(abspath $(OUT))
endif
ifeq ($(UNAME_S),Darwin)
  XCIRCUIT_RPATH_FLAGS += -Wl,-rpath,$(abspath $(OUT)) \
      -Wl,-rpath,$(abspath $(XCIRCUIT_LIB_ALIASES)) \
      -Wl,-rpath,$(abspath $(TCLTK_LIBDIR))
endif

XCIRCUIT_CPPFLAGS := \
    -I$(abspath include) \
    -I$(abspath $(OUT)/upstream/include) \
    -I$(abspath $(TCLTK_PREFIX))/include \
    -I$(abspath include/libxt-build)
# resources.h / Button.c use caddr_t, which glibc gates behind
# _DEFAULT_SOURCE. Apple's libc exposes it unconditionally via
# <sys/types.h>, so local macOS builds pass without the macro; Ubuntu's
# gcc fails Button.c with "caddr_t undeclared" unless it is set.
XCIRCUIT_CPPFLAGS += -D_DEFAULT_SOURCE
# The XCircuit sources predate C99 and trip modern default-error
# diagnostics. clang and gcc spell the pointer-mismatch and
# missing-prototype warnings differently, so gate the compiler-specific
# spellings by platform. Passing clang's names (incompatible-function-
# pointer-types, deprecated-non-prototype) to gcc makes -Wno-error=
# reject an unknown warning, and every compile including configure's own
# link test fails with "C compiler cannot create executables".
#
# incompatible-pointer-types is common to both compilers: the bundled Xw
# widget set passes concrete widget-instance pointers where a generic
# Widget is expected, which recent clang (Xcode 15+) also promotes to an
# error by default.
XCIRCUIT_CFLAGS := $(CFLAGS) $(CFLAGS_EXTRA) \
    -Wno-error=implicit-int \
    -Wno-error=implicit-function-declaration \
    -Wno-error=incompatible-pointer-types
ifeq ($(UNAME_S),Darwin)
  XCIRCUIT_CFLAGS += -Wno-error=incompatible-function-pointer-types \
      -Wno-deprecated-non-prototype
endif
XCIRCUIT_LDFLAGS := -L$(abspath $(XCIRCUIT_LIB_ALIASES)) \
    -L$(abspath $(TCLTK_LIBDIR)) -L$(abspath $(OUT)) $(XCIRCUIT_RPATH_FLAGS)

$(XCIRCUIT_SOURCE_STAMP): mk/xcircuit.mk mk/app-template.mk
	$(call git_checkout_pin,$(XCIRCUIT_URL),$(XCIRCUIT_SRC_DIR),$(XCIRCUIT_REVISION),$(XCIRCUIT_CLONE_FLAGS))
	$(Q)printf '%s\n' '$(XCIRCUIT_REVISION)' > $@

$(XCIRCUIT_LIB_ALIASES_STAMP): $(LIBXT_TARGET) $(LIBXPM_TARGET) \
    $(ICE_COMPAT_TARGET) $(SM_COMPAT_TARGET) $(TARGET) mk/xcircuit.mk mk/app-template.mk
	@mkdir -p $(XCIRCUIT_LIB_ALIASES)
	$(Q)rm -f $(XCIRCUIT_LIB_ALIASES)/libX*.so $(XCIRCUIT_LIB_ALIASES)/libX*.dylib \
	    $(XCIRCUIT_LIB_ALIASES)/libICE*.so $(XCIRCUIT_LIB_ALIASES)/libICE*.dylib \
	    $(XCIRCUIT_LIB_ALIASES)/libSM*.so $(XCIRCUIT_LIB_ALIASES)/libSM*.dylib
	$(call lib_alias_links,$(XCIRCUIT_LIB_ALIASES),$(XCIRCUIT_LIB_ALIAS_PAIRS))
	$(Q)touch $@

.PHONY: xcircuit check-differential-xcircuit xcircuit-clean
## Build XCircuit against the libx11-compat + libXt compatibility stack
xcircuit: $(XCIRCUIT_BIN)

$(XCIRCUIT_BIN): $(XCIRCUIT_SOURCE_STAMP) $(XCIRCUIT_PATCHES) $(PKGCONFIG_FILES) \
    $(XCIRCUIT_LIB_ALIASES_STAMP) $(TCLTK_TK_BUILD_STAMP)
	@mkdir -p $(XCIRCUIT_BUILD_DIR)
	$(Q)rm -f $(XCIRCUIT_LOG)
	$(call stage_work_tree,$(XCIRCUIT_SRC_DIR),$(XCIRCUIT_WORK_DIR),--exclude .git)
	$(call apply_patches,$(XCIRCUIT_WORK_DIR),$(XCIRCUIT_PATCHES))
	# The staged source is a git checkout where every file carries one commit
	# mtime, so make sees a Makefile.am as no older than its Makefile.in and
	# fires xcircuit's maintainer-mode rule (cd . && automake-1.16 --foreign),
	# which is not installed here. Touch the autotools byproducts newer than
	# their .am/.ac sources so no aclocal/automake/autoconf/autoheader
	# regeneration runs during the build.
	#
	# But only when no patch edits an autotools source. If a patch changes a
	# Makefile.am, configure.in, or *.m4, touching the stale generated output
	# (Makefile.in, configure, config.h.in) newer than its patched source would
	# hide that change: the byproduct looks up to date and never regenerates, so
	# the patch is silently dropped. In that case skip the touch and let the
	# maintainer-mode rules rebuild the byproducts from the patched source. The
	# diff-header pattern matches both git-format and plain unified headers.
	$(Q)set -e; touch_ok=1; \
	for patch in $(XCIRCUIT_PATCHES); do \
	    if grep -Eq '^(\+\+\+|---) .*[/ ](Makefile\.am|configure\.(ac|in)|[^/ ]+\.m4)([[:space:]]|$$)' "$$patch"; then \
	        echo "  SKIP    autotools mtime touch ($$patch edits an autotools source)"; \
	        touch_ok=0; \
	    fi; \
	done; \
	if [ "$$touch_ok" = 1 ]; then \
	    find $(XCIRCUIT_WORK_DIR) \( -name aclocal.m4 -o -name configure \
	        -o -name config.h.in -o -name 'Makefile.in' \) -exec touch {} +; \
	fi
	@echo "  CONF    xcircuit"
	$(Q)cd $(XCIRCUIT_WORK_DIR) && \
	    PKG_CONFIG_PATH=$(abspath $(PKGCONFIG_DIR)) \
	    CC='$(CC)' \
	    CPPFLAGS='$(XCIRCUIT_CPPFLAGS)' \
	    CFLAGS='$(XCIRCUIT_CFLAGS)' \
	    LDFLAGS='$(XCIRCUIT_LDFLAGS)' \
	    ./configure --prefix=$(abspath $(XCIRCUIT_BUILD_DIR))/install \
	        --with-tcl=$(abspath $(TCLTK_LIBDIR)) \
	        --with-tk=$(abspath $(TCLTK_LIBDIR)) \
	        --without-cairo \
	        --without-python \
	        --with-xpm=$(abspath $(OUT)) \
	        --x-includes=$(abspath include) \
	        --x-libraries=$(abspath $(XCIRCUIT_LIB_ALIASES)) \
	        $(call app_log,$(XCIRCUIT_LOG))
	@echo "  MAKE    xcircuit"
	$(Q)env -u MAKEFLAGS -u MFLAGS $(MAKE) -C $(XCIRCUIT_WORK_DIR) tcl \
	    librarydir=$(abspath $(XCIRCUIT_WORK_DIR))/lib \
	    scriptsdir=$(abspath $(XCIRCUIT_WORK_DIR))/lib \
	    $(call app_log,$(XCIRCUIT_LOG))
	$(Q)ln -sf ../xcircexec $(XCIRCUIT_WORK_DIR)/lib/xcircexec
	$(Q)ln -sf ../xcircdnull $(XCIRCUIT_WORK_DIR)/lib/xcircdnull
	$(Q)ln -sf ../../xcircexec $(XCIRCUIT_WORK_DIR)/lib/tcl/xcircexec
	$(Q)ln -sf ../../xcircdnull $(XCIRCUIT_WORK_DIR)/lib/tcl/xcircdnull
ifeq ($(UNAME_S),Darwin)
	$(Q)ln -sf xcircuit.dylib $(XCIRCUIT_WORK_DIR)/lib/tcl/xcircuit.so
endif
	$(Q)printf '%s\n' \
	    '#!/bin/sh' \
	    '# Resolve the launcher through PATH when invoked without a slash, so' \
	    '# dirname does not collapse to the caller cwd and the lib dir is found.' \
	    'self=$$0' \
	    'case $$self in */*) ;; *) self=$$(command -v -- "$$self") ;; esac' \
	    'dir=$$(CDPATH= cd -- "$$(dirname -- "$$self")" && pwd)' \
	    'export XCIRCUIT_LIB_DIR="$$dir/lib"' \
	    'exec "$$dir/lib/tcl/xcircuit.sh" "$$@"' \
	    > $(XCIRCUIT_BIN)
	$(Q)chmod 0755 $(XCIRCUIT_BIN)

XCIRCUIT_DIFF_DISPLAY ?= 122
XCIRCUIT_DIFF_MAE_THRESHOLD ?= 0.20
XCIRCUIT_DIFF_CHANGED_THRESHOLD ?= 0.50
XCIRCUIT_DIFF_SCREENSHOT_REGION ?= 0,0,1024,768
$(eval $(call app_differential_defaults,XCIRCUIT,xcircuit))

## Compare XCircuit screenshots for system X11 vs libx11-compat.
check-differential-xcircuit:
	$(call run_differential,XCIRCUIT,xcircuit,XCIRCUIT_DIFF_SCREENSHOT_REGION)

xcircuit-clean:
	@echo "  CLEAN   xcircuit"
	$(Q)rm -rf $(XCIRCUIT_BUILD_DIR)
