# qclone: every recurring command is a target here. Run `make` for the list.
#
# Recorded command lines use repo-relative paths and ~, never the home folder's name.
#
# Each target's output shows live on the terminal and is saved by the
# project's log tool (log= in .treeflow/project-type; runlog) to
# _logs/<target>-<UTC stamp>.log at the repo root; say kk when it finishes.
# _logs must be the link into ~/jorp/qclone/logs (make -C ~/jorp proj-qclone).
#
# Nothing here prints private paths: the tests and the demo use generated
# files, and qclone never writes to stdout at all (but --help and --version):
# everything it shows goes to the terminal's /dev/tty. Objects are built with
# -ffile-prefix-map, so a crash's backtrace and the binary itself name source
# files by their place in the repo, not by where the clone is.

SHELL := /bin/bash
ROOT  := $(patsubst %/,%,$(dir $(abspath $(firstword $(MAKEFILE_LIST)))))
# zig (linux-check) is a Homebrew install; the log tools are in ~/bin (treeflow).
export PATH := /opt/homebrew/bin:$(HOME)/bin:$(PATH)
LOG    := $(shell sed -n 's/^log=//p' $(ROOT)/.treeflow/project-type)
LOGGED  = $(LOG) -n $@ --
# Stricter, for output that may carry paths under ~ (Homebrew's cache): redacts them.
CLEANLOGGED = cleanlog -n $@ --
DEMO   := build/demo
# The version is the latest tag (v0.1.0 -> 0.1.0), or the commit when there is none.
BUILD_VERSION := $(shell git -C $(ROOT) describe --tags --always --dirty 2>/dev/null | sed 's/^v//')
# script(1) gives qclone a pseudo-terminal and copies what it shows to its own stdout,
# so a logged run still gets the numbers: qclone itself writes nothing to stdout.
ONTTY = script -q /dev/null

# --- the C build ------------------------------------------------------------

CC      ?= cc
AR      ?= ar
B       ?= $(ROOT)/build
OPT     ?= -O2
WERROR  ?= -Werror
QAC     := $(ROOT)/vendor/qachunk
MACHINE := $(shell $(CC) -dumpmachine 2>/dev/null)
CFLAGS_QC = $(OPT) -g -std=gnu17 -Wall -Wextra -Wshadow -Wno-unused-parameter -Wno-missing-field-initializers \
            $(WERROR) -D_DARWIN_C_SOURCE -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 \
            -iquote$(ROOT)/src -I$(B)/qachunk/include \
            -DQCLONE_VERSION='"$(or $(BUILD_VERSION),dev)"' \
            -ffile-prefix-map=$(ROOT)/=qclone/
ifneq (,$(findstring darwin,$(MACHINE)))
LDLIBS_QC = -framework CoreFoundation -framework IOKit -lpthread
else
LDLIBS_QC = -lpthread -lm
endif
# Sanitized builds for the tests (Go's tests ran under -race; here: address
# and undefined-behavior checks in make test, threads in make race).
SAN_test = -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined
SAN_race = -fsanitize=thread

LIB_SRC  := $(shell cd $(ROOT) && find src -name '*.c' ! -path 'src/cmd/*' | sort)
CMD_SRC  := $(shell cd $(ROOT) && find src/cmd/qclone -name '*.c' 2>/dev/null | sort)
DEMO_SRC := $(shell cd $(ROOT) && find src/cmd/mkdemo -name '*.c' 2>/dev/null | sort)
HDRS     := $(shell cd $(ROOT) && find src -name '*.h')
# our headers are found by -iquote, so a module named like a system header
# (src/dispatch/dispatch.h, Apple's <dispatch/dispatch.h>) shadows nothing
TEST_HDRS := $(shell cd $(ROOT) && find tests -name '*.h')
TEST_DIRS := $(shell cd $(ROOT) && find tests -mindepth 1 -maxdepth 1 -type d ! -name vectors ! -name golden | sed 's|tests/||' | sort)

# $(call objs,variant,sources): the object files for a variant (rel, test, race).
objs = $(patsubst %.c,$(B)/$(1)/obj/%.o,$(2))

define VARIANT
$(B)/$(1)/obj/%.o: $(ROOT)/%.c $(addprefix $(ROOT)/,$(HDRS) $(TEST_HDRS)) $(B)/qachunk/libqachunk.a
	@mkdir -p $$(dir $$@) && $$(CC) $$(CFLAGS_QC) $(2) -iquote$(ROOT)/tests -DQCLONE_REPO='"$(ROOT)"' -c -o $$@ $$<
$(B)/$(1)/libqclone.a: $(call objs,$(1),$(LIB_SRC))
	@rm -f $$@ && $$(AR) rcs $$@ $$^
endef
$(eval $(call VARIANT,rel,))
$(eval $(call VARIANT,test,$(SAN_test)))
$(eval $(call VARIANT,race,$(SAN_race)))

$(B)/qachunk/libqachunk.a: $(shell find $(QAC)/src $(QAC)/include $(QAC)/vendor -type f 2>/dev/null)
	@$(MAKE) --no-print-directory -C $(QAC) lib O=$(B)/qachunk

$(B)/qclone: $(call objs,rel,$(CMD_SRC)) $(B)/rel/libqclone.a $(B)/qachunk/libqachunk.a
	@$(CC) -o $@ $^ $(LDLIBS_QC)
$(B)/mkdemo: $(call objs,rel,$(DEMO_SRC)) $(B)/rel/libqclone.a $(B)/qachunk/libqachunk.a
	@$(CC) -o $@ $^ $(LDLIBS_QC)

$(B)/ceilings: $(call objs,rel,bench/ceilings.c) $(B)/rel/libqclone.a $(B)/qachunk/libqachunk.a
	@$(CC) -o $@ $^ $(LDLIBS_QC)

# One test binary per tests/<module>/ folder, in each sanitized variant.
define TESTBIN
$(B)/$(2)/tests/$(1): $(call objs,$(2),$(shell cd $(ROOT) && find tests/$(1) -name '*.c') tests/t.c) $(B)/$(2)/libqclone.a $(B)/qachunk/libqachunk.a $(if $(CMD_SRC),$(B)/qclone)
	@mkdir -p $$(dir $$@) && $$(CC) $(3) -o $$@ $$(filter %.o %.a,$$^) $(LDLIBS_QC)
endef
$(foreach t,$(TEST_DIRS),$(eval $(call TESTBIN,$(t),test,$(SAN_test))))
$(foreach t,$(TEST_DIRS),$(eval $(call TESTBIN,$(t),race,$(SAN_race))))

# qachunk's own tests, built by its Makefile into qclone's build: AES, BLAKE3's
# official vectors, and the chunker's shared vectors (the ones RevFS checks too)
$(B)/qachunk/test_qachunk: $(B)/qachunk/libqachunk.a
	@$(MAKE) --no-print-directory -C $(QAC) $(B)/qachunk/test_qachunk O=$(B)/qachunk
QAC_TEST = $(B)/qachunk/test_qachunk --blake3 $(QAC)/tests/vectors/blake3_test_vectors.json --vectors $(QAC)/tests/vectors/chunks.txt

TESTS_test := $(addprefix $(B)/test/tests/,$(TEST_DIRS))
TESTS_race := $(addprefix $(B)/race/tests/,$(TEST_DIRS))
# copier's tests run first and alone: some time a simulated drive, and the
# rest beside them load the machine enough to throw those timings off.
RUN_TESTS = fail=0; for t in $(filter %/copier,$(1)); do QCLONE_BIN=$(B)/qclone $$t || fail=1; done; \
            for t in $(filter-out %/copier,$(1)); do QCLONE_BIN=$(B)/qclone $$t || fail=1; done; \
            if $(QAC_TEST) > /dev/null; then echo "ok   qachunk: AES, BLAKE3 and the shared chunk vectors"; else echo "FAIL qachunk"; fail=1; fi; exit $$fail

.DEFAULT_GOAL := help
.PHONY: help build test race demo demo-fixed demo-rescue demo-spinning install release brew-check \
        survey scan mask-study linux-check qachunk-sync qachunk-check ceilings

help:
	@grep -E '^## ' $(firstword $(MAKEFILE_LIST)) | sed 's/^## /  /'

## build: build build/qclone and the demo-data generator
build:
	@cd $(ROOT) && $(LOGGED) sh -c '$(MAKE) --no-print-directory $(B)/qclone $(B)/mkdemo && echo built build/qclone and build/mkdemo'

## test: every test, built with the address and undefined-behavior sanitizers (copies against a
##   simulated degraded SSD, scans of temporary fixtures, the chunker's shared vectors). Copy
##   mode's tests run first, on their own: some time a simulated drive.
test:
	@cd $(ROOT) && $(LOGGED) sh -c '$(MAKE) --no-print-directory -j8 $(B)/qclone $(TESTS_test) $(B)/qachunk/test_qachunk && $(call RUN_TESTS,$(TESTS_test))'

## race: every test again under the thread sanitizer (the C stand-in for Go's race detector)
race:
	@cd $(ROOT) && $(LOGGED) sh -c '$(MAKE) --no-print-directory -j8 $(B)/qclone $(TESTS_race) $(B)/qachunk/test_qachunk && $(call RUN_TESTS,$(TESTS_race))'

## qachunk-sync: copy ~/proj/qrux/qachunk's committed main into vendor/qachunk (the one chunker
##   library, shared with RevFS), recording its commit in vendor/qachunk/.REV; commit the result
qachunk-sync:
	@cd $(ROOT) && $(LOGGED) sh -c 'test -z "$$(git -C ../qachunk status --porcelain)" || { echo "qachunk has uncommitted changes"; exit 1; }; rm -rf vendor/qachunk && mkdir -p vendor/qachunk && git -C ../qachunk archive main | tar -x -C vendor/qachunk && rm -f vendor/qachunk/PROJ_META.md && git -C ../qachunk rev-parse main > vendor/qachunk/.REV && echo "vendor/qachunk is qachunk $$(cat vendor/qachunk/.REV)"'

## qachunk-check: fail if vendor/qachunk differs from ~/proj/qrux/qachunk's main
qachunk-check:
	@cd $(ROOT) && $(LOGGED) sh -c 'tmp=$$(mktemp -d) && git -C ../qachunk archive main | tar -x -C $$tmp && rm -f $$tmp/PROJ_META.md && diff -r --exclude=.REV $$tmp vendor/qachunk && test "$$(cat vendor/qachunk/.REV)" = "$$(git -C ../qachunk rev-parse main)" && echo "vendor/qachunk matches qachunk $$(cat vendor/qachunk/.REV)"; s=$$?; rm -rf $$tmp; exit $$s'

## linux-check: compile qclone and every test for Linux (x86-64 and arm64, with zig cc); it
##   doesn't run them (that needs a Linux machine)
linux-check:
	@cd $(ROOT) && $(LOGGED) sh -c 'for t in x86_64-linux-gnu aarch64-linux-gnu; do $(MAKE) --no-print-directory CC="zig cc -target $$t" AR="zig ar" B=$(B)/linux-$$t SAN_test= $(B)/linux-$$t/qclone $(addprefix $(B)/linux-$$t/test/tests/,$(TEST_DIRS)) || exit 1; echo linux $$t: build OK; done'

## ceilings DIR=/scratch/folder [FILES=2000] [SIZE=3145728] [HASH=goldilocks|toeplitz]: the
##   v8 acceptance numbers (spec Behavior 6, T1 T3 T4 T5): makes a file set in
##   DIR/qclone-ceilings (FILES x SIZE bytes, kept for reuse), measures the read ceiling and
##   the CPU ceiling on uncached reads, then scans the set with build/qclone and judges it.
##   T1's full shape is FILES=2000 SIZE=300000000 (about 600 GB written to DIR's disk).
##   Logged by cleanlog, which redacts DIR's path.
ceilings:
	@test -n "$(DIR)" || { echo "usage: make ceilings DIR=/scratch/folder [FILES=2000] [SIZE=3145728] [HASH=goldilocks|toeplitz]"; exit 2; }
	@cd $(ROOT) && $(MAKE) --no-print-directory $(B)/qclone $(B)/ceilings && cleanlog -n $@ -- build/ceilings "$(DIR)" --files $(or $(FILES),2000) --size $(or $(SIZE),3145728) --hash $(or $(HASH),goldilocks)
