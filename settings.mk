# What sdk/component.mk has to know about slopcc.

# slopcc compiles all of sloplibc. The packages and the build driver name its files by
# sloplibc/, so make copies the SDK's source there and then starts again.
# A sloplibc.lock puts a candidate of sloplibc there instead (D-260), whose vars.mk includes
# objects.mk.
BUILD_FILES += sloplibc/objects.mk
ifeq ($(filter sloplibc,$(LIBRARIES)),)
include sloplibc/objects.mk
sloplibc/objects.mk: sdk/source/sloplibc/objects.mk
	@rm -rf sloplibc build/sloplibc
	@mkdir -p build
	@cp -R sdk/source/sloplibc build/sloplibc
	@mv build/sloplibc sloplibc

.PHONY: sloplibc-copy-test
CHECK_TARGETS += sloplibc-copy-test
sloplibc-copy-test:
	@diff -r sdk/source/sloplibc sloplibc
	@echo "sloplibc-copy-test: PASS"

$(LIBDIR)/libsloplibc.a: $(SLOPLIBC_LIB)
	@mkdir -p $(dir $@)
	@cp $< $@
else
sloplibc-copy-test:
endif

# slophello, which the suites of the packages build with slopcc: its source and its recipe, as its release has
# them. slophello.sums has the SHA-256 of each file. Git ignores the copies.
SLOPHELLO_RELEASE := https://raw.githubusercontent.com/Slopinux/slophello/v1.0.2
SLOPHELLO_FILES   := $(shell sed 's/.*  //' slophello.sums)
$(SLOPHELLO_FILES) &: slophello.sums
	@set -eu; while read -r sum file; do \
	    case $$file in slophello/recipe/*) url=$${file#*/} ;; *) url=$$file ;; esac; \
	    url=$(SLOPHELLO_RELEASE)/$$url; \
	    mkdir -p "$${file%/*}"; $(GET); \
	done <slophello.sums
slopcc-packages-test: $(SLOPHELLO_FILES)

.PHONY: slophello-copy-test
CHECK_TARGETS += slophello-copy-test
slophello-copy-test: $(SLOPHELLO_FILES)
	@sha256sum --check --strict --quiet slophello.sums
	@echo "slophello-copy-test: PASS"

# build/bin/cc looks for the library beside its own directory.
CC_ROOT_FILES += $(LIBDIR)/libsloplibc.a

# The fuzzers include headers of slopcc/ by name, as rules.mk compiles them.
analyze: private CFLAGS += -Islopcc

UBSAN_PROGRAMS := slopcc-ubsan slopas-ubsan slopld-ubsan sloparc-ubsan cc-ubsan

# The programs of a release are those of stage 2, so RELEASE_PROGRAMS is empty, from which
# sdk/component.mk takes the ordinary programs that repro-check builds a second time.
override REPRO_FILES := $(patsubst %-ubsan,bin/%,$(UBSAN_PROGRAMS)) $(UBSAN_PROGRAMS:%=bin/%)

$(eval $(call BOOT_TEST,slopcc,tests/slopcc/boot.sl,slopcc slopas slopld sloparc cc))

# A release is two packages of stage 2's tools, slopcc and slopcc-bootstrap, as
# scripts/make-slopcc-packages.py prepares them, each in its own directory of build/release
# laid out as release.py does it. The version is in that script, and nothing given to make may
# change it (#552). slopcc is also tried as an update from version 0.0.0; the starting package
# has no recipe. slopcc needs the package sloplibc (D-261), which the trial gets from the library
# that stage 2 built, with the headers beside it.
override RELEASE_VERSION := $(shell sed -n 's/^VERSIONS = {"slopcc": "\([0-9.]*\)".*/\1/p' \
                                scripts/make-slopcc-packages.py)

# $(1): what make slopcc-packages wrote, $(2): a new directory, $(3): the packages
define LAY_OUT
	@set -eu; umask 022; mkdir $(2); for name in $(3); do \
	    mkdir $(2)/$$name; \
	    cp -pR $(1)/packages/$$name $(2)/$$name/tree; \
	    if [ -e $(1)/recipes/$$name ]; then cp -pR $(1)/recipes/$$name $(2)/$$name/recipe; fi; \
	    sed -n "s,  recipes/$$name/,  recipe/,p" $(1)/SHA256SUMS >$(2)/$$name/SHA256SUMS; \
	    sed -n "s,  packages/$$name/,  tree/,p" $(1)/SHA256SUMS >>$(2)/$$name/SHA256SUMS; \
	done
endef

.PHONY: release
release: override SLOPCC_VERSION := $(RELEASE_VERSION)
release: slopcc-packages sloplibc-copy-test
	$(CHECK_VERSION)
	@$(MAKE) --no-print-directory SLOPCC_PACKAGES=$(BUILD)/previous-packages \
	    SLOPCC_VERSION=0.0.0 slopcc-packages
	$(call LAY_OUT,$(BUILD)/previous-packages,build/previous,slopcc)
	$(call LAY_OUT,$(SLOPCC_PACKAGES),build/release,slopcc slopcc-bootstrap)
	@rm -rf build/beside
	@umask 022; PYTHONPATH=$(SDK) $(PYTHON) -B scripts/make-trial-library.py $(SLOPCC2)-O0 \
	    build/beside/sloplibc
	@for part in tree recipe; do \
	    grep -qxF 'version = "$(RELEASE_VERSION)"' build/release/slopcc/$$part/package.toml || { \
	        echo "release: slopcc/$$part/package.toml does not have version $(RELEASE_VERSION)" >&2; \
	        exit 1; \
	    }; \
	done
	@cd build/release && sha256sum slopcc/SHA256SUMS slopcc-bootstrap/SHA256SUMS >SHA256SUMS
	@$(PYTHON) $(SDK)/release.py try build/release/slopcc $(SDK)/bin/spam \
	    --previous build/previous/slopcc --beside build/beside/sloplibc
	@$(PYTHON) $(SDK)/release.py try build/release/slopcc-bootstrap $(SDK)/bin/spam

# The rules above, in a copy of this repository.
.PHONY: repository-test repository-library-test
CHECK_TARGETS += repository-test
repository-test: sdk/component.mk $(SLOPHELLO_FILES)
	@BUILD="$(BUILD)" MAKE="$(MAKE_COMMAND)" CC="$(CC)" LD="$(LD)" PYTHON="$(PYTHON)" \
	    $(PYTHON) -B tests/slopcc/repository_test.py

# A sloplibc.lock, with the sloplibc of Slopinux/slopinux: the SDK does not have its vars.mk and
# library.mk.
repository-library-test: system
	@BUILD="$(BUILD)" MAKE="$(MAKE_COMMAND)" CC="$(CC)" LD="$(LD)" PYTHON="$(PYTHON)" \
	    $(PYTHON) -B tests/slopcc/repository_test.py build/slopinux/sloplibc

# The suites that compile all of Slopinux (D-253, D-255) run in a checkout of
# Slopinux/slopinux in build/slopinux, in which this repository's files replace its own.
# slopinux.commit is one line: the full ID of a commit there, by which git checks what it
# fetches, and the address. The user's global git settings may not turn that into
# another one. The + of the recipes below shares the jobs of make -j.
# PACKAGE_SUITE is one file from spam's own repository: a commit, the address and the file. The one
# at slopinux.commit wants the C library in slopcc's package, which 0.2.0 does not have (D-261).
PACKAGE_SUITE := a2704eb9d17bf61a36c3a387ea1585ae7dd02751 https://github.com/Slopinux/spam.git \
                 tests/spam/slopcc-package.rs
SYSTEM_MAKE = $(MAKE) --no-print-directory -C build/slopinux BUILD=$(CURDIR)/build/slopinux/build
.PHONY: system system-check system-stage2 system-stage2-opt
system: $(SLOPHELLO_FILES)
	@set -eu; export GIT_CONFIG_GLOBAL=/dev/null; read -r commit url <slopinux.commit; \
	case $$url in https://*) ;; *) echo "slopinux.commit: not an https address" >&2; exit 1 ;; esac; \
	[ $${#commit} -eq 40 ] || { echo "slopinux.commit: not a full commit ID" >&2; exit 1; }; \
	[ -e build/slopinux/.git ] || git init --quiet build/slopinux; \
	cd build/slopinux; \
	git cat-file -e "$$commit^{commit}" 2>/dev/null || \
	    git fetch --quiet --depth 1 "$$url" "$$commit"; \
	git checkout --quiet --force --detach "$$commit"; \
	set -- $(PACKAGE_SUITE); \
	git cat-file -e "$$1^{commit}" 2>/dev/null || git fetch --quiet --depth 1 "$$2" "$$1"; \
	git checkout --quiet "$$1" -- "$$3"
	@rm -rf build/slopinux/slopcc build/slopinux/tests/slopcc \
	    build/slopinux/spam/recipes/slopcc build/slopinux/spam/recipes/slopcc-bootstrap \
	    build/slopinux/spam/recipes/slophello build/slopinux/slophello/recipe
	@cp -pR slopcc build/slopinux/
	@cp -pR tests/slopcc build/slopinux/tests/
	@cp -pR spam/recipes/slopcc spam/recipes/slopcc-bootstrap build/slopinux/spam/recipes/
	@cp -pR slophello/recipe slophello/slophello.c build/slopinux/slophello/
	@cp -p scripts/slopcc-stage2.mk scripts/count-insns.sh scripts/qemu-insn-count.c \
	    scripts/make-slopcc-packages.py build/slopinux/scripts/

# The three fuzzers also run in make check, with fewer sources to change. The last suite builds
# the recipe with the starting package in spam's sandbox and compares it with the package, so a
# recipe that no longer gives the released files is noticed before a release.
system-check: system repository-library-test $(BUILD)/.audit-slopcc $(BUILD)/.audit-slopas \
              $(BUILD)/.audit-slopld $(BUILD)/.audit-sloparc
	+@SLOPCC_TOOLS=$(BIN) $(SYSTEM_MAKE) slopcc-fuzz slopcc-parse-fuzz slopcc-sema-fuzz \
	    $(SLOPCC_SYSTEM_SUITES) slopcc-libc-stage2
	+@SLOPCC_TOOLS=$(BIN) $(SYSTEM_MAKE) slopcc-opt-suites \
	    SLOPCC_OPT_SUITES="$(filter $(SLOPCC_SYSTEM_SUITES),$(SLOPCC_ALL_OPT_SUITES))"
	+@$(SYSTEM_MAKE) run-test-slopcc-package
	@echo "system-check: PASS"

# All suites of slopcc again on the slopcc that it compiled itself, without and with -O1.
system-stage2 system-stage2-opt: system
	+@$(SYSTEM_MAKE) slopcc-$(@:system-%=%)-suites
	@echo "$@: PASS"
