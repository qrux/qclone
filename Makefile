# qclone: every recurring command is a target here. Run `make` for the list.
#
# Recorded command lines use repo-relative paths and ~, never the home folder's name.
#
# Each target's output shows live on the terminal and is saved by the
# project's log tool (log= in .treeflow/project-type; runlog) to
# logs/<target>-<UTC stamp>.log at the repo root; say kk when it finishes.
# logs/ is a plain folder that git ignores (~/jorp retired, December 10th, 2026).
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
            -iquote$(ROOT)/src -I$(B)/qachunk/include -I$(ROOT)/vendor/scrypt \
            -DQCLONE_VERSION='"$(or $(BUILD_VERSION),dev)"' \
            -ffile-prefix-map=$(ROOT)/=qclone/
ifneq (,$(findstring darwin,$(MACHINE)))
# Foundation, Security and LocalAuthentication: qclone's key (src/key/se_darwin.m, qclone 9.1 W1)
LDLIBS_QC = -framework CoreFoundation -framework IOKit -framework Foundation -framework Security \
            -framework LocalAuthentication -lpthread
OBJC_SRC  = $(shell cd $(ROOT) && find src -name '*.m' | sort)
else
LDLIBS_QC = -lpthread -lm
endif
# Sanitized builds for the tests (Go's tests ran under -race; here: address
# and undefined-behavior checks in make test, threads in make race).
SAN_test = -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined
SAN_race = -fsanitize=thread

# vendor/scrypt: Tarsnap's reference scrypt, for the key's recovery codes (qclone 9.1 W1)
LIB_SRC  := $(shell cd $(ROOT) && find src -name '*.c' ! -path 'src/cmd/*' | sort) $(OBJC_SRC) \
            vendor/scrypt/crypto_scrypt-ref.c
CMD_SRC  := $(shell cd $(ROOT) && find src/cmd/qclone -name '*.c' 2>/dev/null | sort)
DEMO_SRC := $(shell cd $(ROOT) && find src/cmd/mkdemo -name '*.c' 2>/dev/null | sort)
HDRS     := $(shell cd $(ROOT) && find src -name '*.h')
# our headers are found by -iquote, so a module named like a system header
# (src/dispatch/dispatch.h, Apple's <dispatch/dispatch.h>) shadows nothing
TEST_HDRS := $(shell cd $(ROOT) && find tests -name '*.h')
TEST_DIRS := $(shell cd $(ROOT) && find tests -mindepth 1 -maxdepth 1 -type d ! -name vectors ! -name golden | sed 's|tests/||' | sort)

# $(call objs,variant,sources): the object files for a variant (rel, test, race).
objs = $(patsubst %,$(B)/$(1)/obj/%.o,$(basename $(2)))

define VARIANT
$(B)/$(1)/obj/%.o: $(ROOT)/%.c $(addprefix $(ROOT)/,$(HDRS) $(TEST_HDRS)) $(B)/qachunk/libqachunk.a
	@mkdir -p $$(dir $$@) && $$(CC) $$(CFLAGS_QC) $(2) -iquote$(ROOT)/tests -DQCLONE_REPO='"$(ROOT)"' -c -o $$@ $$<
$(B)/$(1)/obj/%.o: $(ROOT)/%.m $(addprefix $(ROOT)/,$(HDRS))
	@mkdir -p $$(dir $$@) && $$(CC) $$(CFLAGS_QC) $(2) -fobjc-arc -c -o $$@ $$<
$(B)/$(1)/libqclone.a: $(call objs,$(1),$(LIB_SRC))
	@rm -f $$@ && $$(AR) rcs $$@ $$^
endef
$(eval $(call VARIANT,rel,))
# The test builds carry the key's test hook (key_test_use: an in-memory key, no Touch ID; Q,
# qclone 9.1 question 7); the release build (rel) never does.
$(eval $(call VARIANT,test,$(SAN_test) -DQCLONE_KEY_TEST_HOOK))
$(eval $(call VARIANT,race,$(SAN_race) -DQCLONE_KEY_TEST_HOOK))

$(B)/qachunk/libqachunk.a: $(shell find $(QAC)/src $(QAC)/include $(QAC)/vendor -type f 2>/dev/null)
	@$(MAKE) --no-print-directory -C $(QAC) lib O=$(B)/qachunk

# The version is compiled into main.c, so main.c's objects depend on a stamp
# that changes only when the version does: a binary always names its commit.
VERSION_STAMP = $(B)/version-$(subst /,_,$(or $(BUILD_VERSION),dev))
$(VERSION_STAMP):
	@mkdir -p $(B) && rm -f $(B)/version-* && touch $@
$(B)/rel/obj/src/cmd/qclone/main.o $(B)/test/obj/src/cmd/qclone/main.o $(B)/race/obj/src/cmd/qclone/main.o: $(VERSION_STAMP)

$(B)/qclone: $(call objs,rel,$(CMD_SRC)) $(B)/rel/libqclone.a $(B)/qachunk/libqachunk.a
	@$(CC) -o $@ $^ $(LDLIBS_QC)
$(B)/mkdemo: $(call objs,rel,$(DEMO_SRC)) $(B)/rel/libqclone.a $(B)/qachunk/libqachunk.a
	@$(CC) -o $@ $^ $(LDLIBS_QC)

$(B)/ceilings: $(call objs,rel,bench/ceilings.c) $(B)/rel/libqclone.a $(B)/qachunk/libqachunk.a
	@$(CC) -o $@ $^ $(LDLIBS_QC)

# BLAKE3 against SHA-256 (bench/hashbench.c; not part of qclone)
$(B)/hashbench: $(call objs,rel,bench/hashbench.c) $(B)/qachunk/libqachunk.a
	@$(CC) -o $@ $^ $(LDLIBS_QC)

# Q's Touch ID check of the key (probe/keyopen; not part of qclone)
$(B)/keyopen: $(call objs,rel,probe/keyopen/keyopen.c) $(B)/rel/libqclone.a $(B)/qachunk/libqachunk.a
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
.PHONY: help build test _test binary race demo demo-fixed demo-rescue demo-spinning install release brew-check \
        survey scan mask-study linux-check qachunk-sync qachunk-check ceilings touchid-probe \
        make-key show-key recover-key key-open-check hash-bench watch

help:
	@grep -E '^## ' $(firstword $(MAKEFILE_LIST)) | sed 's/^## /  /'

## build: build build/qclone and the demo-data generator
build:
	@cd $(ROOT) && $(LOGGED) sh -c '$(MAKE) --no-print-directory $(B)/qclone $(B)/mkdemo && echo built build/qclone and build/mkdemo'

## test: every test, built with the address and undefined-behavior sanitizers (copies against a
##   simulated degraded SSD, scans of temporary fixtures, the chunker's shared vectors). Copy
##   mode's tests run first, on their own: some time a simulated drive (a few minutes).
test:
	@cd $(ROOT) && $(LOGGED) $(MAKE) --no-print-directory _test

# _test is test without the log (make release runs it inside its own).
_test:
	@cd $(ROOT) && $(MAKE) --no-print-directory -j8 $(B)/qclone $(TESTS_test) $(B)/qachunk/test_qachunk && $(call RUN_TESTS,$(TESTS_test))

# binary is build/qclone alone, unlogged: what the Homebrew formula and the
# release script build from a tarball (no git, so BUILD_VERSION= is given).
binary: $(B)/qclone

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

## demo: copy about 1 GB of generated files with --simulate degraded, so you can watch the
##   display, the stuck reads and the tuner at work on a pretend failing SSD (about a
##   minute). The display draws on the terminal; the log gets nothing but the outcome.
demo:
	@cd $(ROOT) && $(LOGGED) sh -c '$(MAKE) --no-print-directory $(B)/qclone $(B)/mkdemo && build/mkdemo $(DEMO)/src && rm -rf $(DEMO)/dst && build/qclone --simulate degraded --errors $(DEMO)/errors.txt $(DEMO)/src/ $(DEMO)/dst'

## demo-spinning: the demo tree from a simulated spinning disk with weak spots, onto a
##   destination treated as spinning (finder layout), so you can watch the sweep skip past
##   weak spots, then the gentle return and the grind, and the buffer feeding the writer.
##   Ends with status 1: a few weak spots never read, and those files stay unfinished.
demo-spinning:
	@cd $(ROOT) && $(LOGGED) sh -c '$(MAKE) --no-print-directory $(B)/qclone $(B)/mkdemo && build/mkdemo $(DEMO)/src && rm -rf $(DEMO)/dst-spinning && { build/qclone --simulate weak --medium-dst hdd --errors $(DEMO)/errors-spinning.txt $(DEMO)/src/ $(DEMO)/dst-spinning || test $$? -eq 1; }'

## demo-fixed: the same copy the way rclone copies, to compare: 4 files at once, one 1M read
##   each, in order, no lanes, never tuned
demo-fixed:
	@cd $(ROOT) && $(LOGGED) sh -c '$(MAKE) --no-print-directory $(B)/qclone $(B)/mkdemo && build/mkdemo $(DEMO)/src && rm -rf $(DEMO)/dst && build/qclone --simulate degraded --fixed --no-lanes --readers 4 --chunk 1M --order dfs --errors $(DEMO)/errors.txt $(DEMO)/src/ $(DEMO)/dst'

## demo-rescue: the copy from a simulated failing SSD that has some unreadable sectors: once
##   plain (unreadable spots mapped to 4 KiB, those files kept unfinished), then again with
##   --rescue (only the spots are read again; the files are installed with zeros there). Both
##   runs end with status 1, as any run with unreadable spots does; that is expected here.
demo-rescue:
	@cd $(ROOT) && $(LOGGED) sh -c '$(MAKE) --no-print-directory $(B)/qclone $(B)/mkdemo && build/mkdemo $(DEMO)/src && rm -rf $(DEMO)/dst-rescue && { build/qclone --simulate failing --errors $(DEMO)/errors-1.txt $(DEMO)/src/ $(DEMO)/dst-rescue || test $$? -eq 1; } && { build/qclone --simulate failing --rescue --errors $(DEMO)/errors-2.txt $(DEMO)/src/ $(DEMO)/dst-rescue || test $$? -eq 1; }'

## install: refuses. Homebrew's is the only installed qclone (Q, December 16th, 2026):
##   make release VERSION=x.y.z, then brew upgrade qclone. A second copy in ~/bin went
##   stale beside it and the stale one ran.
install:
	@echo "qclone is installed only through Homebrew: make release VERSION=x.y.z, then brew upgrade qclone" >&2; exit 2

## survey VOL=folder [LAYOUT=finder|unix]: how the files under a folder sit on their disk
##   (spec v6.2 5.2, a measurement): extents per file, the gaps between extents in disk
##   order, and how far the copy's order is from disk order. Read-only: metadata only, no
##   file data, nothing written. Numbers only, on the terminal and in the log (qclone runs
##   under script(1), since it writes nothing to stdout); logged by cleanlog, which
##   redacts the folder's path.
survey:
	@test -n "$(VOL)" || { echo "usage: make survey VOL=/path/to/folder [LAYOUT=finder|unix]"; exit 2; }
	@cd $(ROOT) && $(MAKE) --no-print-directory $(B)/qclone && cleanlog -n $@ -- $(ONTTY) build/qclone --survey $(if $(LAYOUT),--layout $(LAYOUT)) "$(VOL)"

## scan DIR=/path [DUPLOG=file] [BUFFER=8G] [WORKERS=N] [IGNORE_NOATIME=1] [FILES_ONLY=1]: the
##   read-only duplication scan (spec v7.3 section 5, v8's reading) of a folder: nothing in it
##   changes. What the terminal shows (counts, totals, extensions, the folder's own path) reaches
##   the log through script(1), since qclone writes nothing to stdout; logged by cleanlog, which
##   redacts paths. DUPLOG lists every duplicated file by path; it must be outside DIR and not
##   exist yet. The error file (stall records, the run's bounds; it names paths, so it stays
##   out of logs/) is <stamp>-qclone-errors.txt in the repo folder, as qclone's default.
scan:
	@test -n "$(DIR)" || { echo "usage: make scan DIR=/path/to/folder [DUPLOG=file] [BUFFER=8G] [WORKERS=N] [IGNORE_NOATIME=1] [FILES_ONLY=1]"; exit 2; }
	@cd $(ROOT) && $(MAKE) --no-print-directory $(B)/qclone && cleanlog -n $@ -- $(ONTTY) build/qclone --scan $(if $(FILES_ONLY),--files-only) $(if $(IGNORE_NOATIME),--ignore-noatime) $(if $(BUFFER),--buffer $(BUFFER)) $(if $(WORKERS),--workers $(WORKERS)) $(if $(DUPLOG),--duplog "$(DUPLOG)") "$(DIR)"

## mask-study DIR=/path [IGNORE_NOATIME=1] [BUFFER=8G]: read-only; compares six mask candidates
##   for Chk-PHTE on DIR's files (spec v7.3 5.21, under v8's chunker). Numbers only, on the
##   terminal, in the log, and in logs/mask-study-<UTC stamp>.txt (the block to paste into chat).
mask-study:
	@test -n "$(DIR)" || { echo "usage: make mask-study DIR=/path/to/folder [IGNORE_NOATIME=1] [BUFFER=8G]"; exit 2; }
	@cd $(ROOT) && $(MAKE) --no-print-directory $(B)/qclone && cleanlog -n $@ -- $(ONTTY) build/qclone --mask-study $(if $(IGNORE_NOATIME),--ignore-noatime) $(if $(BUFFER),--buffer $(BUFFER)) --create-mask-stats logs/mask-study-$$(date -u +%Y%m%d-%H%M%SZ).txt "$(DIR)"

## touchid-probe [SEAL_ONLY=1]: see qclone 9's key prompt before the key is built (spec 9.1 W1):
##   makes a Secure Enclave key in memory, seals 32 random bytes to it, then opens the seal twice
##   with one context. The first open shows macOS's Touch ID sheet; the second shouldn't. Writes
##   nothing, prints no secret and no path. SEAL_ONLY=1 stops before the prompt. macOS only.
touchid-probe:
	@cd $(ROOT) && mkdir -p build && $(CC) -O2 -Wall -Wextra -Werror -fobjc-arc -o build/touchid-probe probe/touchid/touchid.m -framework Foundation -framework Security -framework LocalAuthentication && $(LOGGED) build/touchid-probe $(if $(SEAL_ONLY),--seal-only)

## make-key: make the treeflow.ai file key (qclone 9.1 W1) in ~/.config/treeflow.ai/file-key.json, sealed to this Mac's
##   Secure Enclave (no Touch ID), and show its ten recovery codes once, on the terminal. The codes
##   never reach the log: qclone writes them to /dev/tty, which the log tool doesn't see. Refuses if
##   the key file exists.
make-key:
	@cd $(ROOT) && $(MAKE) --no-print-directory $(B)/qclone && $(LOGGED) build/qclone --make-key

## show-key: what ~/.config/treeflow.ai/file-key.json holds and what opens it; no Touch ID, the key isn't
##   opened. The lines (no secrets; the home folder shown as ~) reach the log through script(1).
show-key:
	@cd $(ROOT) && $(MAKE) --no-print-directory $(B)/qclone && $(LOGGED) $(ONTTY) build/qclone --show-key

## recover-key: asks for one recovery code (not shown, not logged), opens qclone's key with it,
##   seals it to this Mac's Secure Enclave again and uses the code up. No Touch ID.
recover-key:
	@cd $(ROOT) && $(MAKE) --no-print-directory $(B)/qclone && $(LOGGED) build/qclone --recover-key

## key-open-check: the step the tests can't take (Touch ID, twice): in a temporary folder of its own
##   (never ~/.config/treeflow.ai), makes a key with qclone's code, opens it with Touch ID, checks recovery
##   code 1 opens to the same key, recovers with code 2, and opens the new seal with Touch ID.
##   Prints outcomes only; removes its folder at the end. macOS only.
key-open-check:
	@cd $(ROOT) && $(MAKE) --no-print-directory $(B)/keyopen && $(LOGGED) build/keyopen

## hash-bench: BLAKE3 against SHA-256 on this Mac, for the shared file-hash record (Q, December
##   10th, 2026). Timed, about 1 minute. From memory, files of 4 KiB to 1 GiB: BLAKE3's official C
##   library (NEON) and CommonCrypto's SHA-256, one thread, and 8 files at once on 8 threads; then
##   a 1 GiB file through the page cache, and shasum, sha256sum, openssl and b3sum (if installed)
##   on it. Scratch files only, in a folder of its own under /private/tmp, removed after. CSV.
hash-bench:
	@cd $(ROOT) && $(MAKE) --no-print-directory $(B)/hashbench && $(LOGGED) bench/hashbench.sh

## tuner-diag: copy the demo tree through the simulated drive in hash order, dfs order, and
##   rclone's way, then through the simulated bridged drive with v4's 256K reads and with one
##   command per read; print each one's time, the queue measured, what was in flight in each
##   lane, how many fresh files were quarantined, what the probes found, and every decision
##   of both tuners; several minutes. For working on the tuners.
tuner-diag:
	@cd $(ROOT) && $(LOGGED) sh -c '$(MAKE) --no-print-directory $(B)/mkdemo $(B)/test/tests/copier && build/mkdemo $(DEMO)/src && QCLONE_DIAG_SRC=$$PWD/$(DEMO)/src build/test/tests/copier -v -run diag_runs'

## release VERSION=x.y.z [DRY_RUN=1]: publish a version through the Homebrew tap. A new
##   version: checks main is clean and pushed, runs the tests, tags vx.y.z and pushes the
##   tag. Then (new or existing tag) builds GitHub's tarball the formula's way, writes
##   Formula/qclone.rb with its checksum into the tap (<owner>/homebrew-tap, cloned into
##   build/) and pushes it. DRY_RUN=1 does everything but the pushes. packaging/homebrew/
release:
	@cd $(ROOT) && $(LOGGED) packaging/homebrew/release.sh "$(VERSION)"

## brew-check: install qclone from the published tap exactly as a user would (taps it,
##   runs brew audit, builds it from source, runs the formula's test). Installs qclone
##   into Homebrew. Logged by cleanlog: Homebrew prints paths under ~, which it redacts.
brew-check:
	@cd $(ROOT) && owner=$$(git remote get-url origin | sed -E 's#^git@[^:]+:([^/]+)/.*#\1#') && \
	$(CLEANLOGGED) sh -c "brew tap $$owner/tap && brew audit --strict --online $$owner/tap/qclone && brew install --build-from-source $$owner/tap/qclone && brew test $$owner/tap/qclone && qclone --version"

# --- qcopied: has a failing drive been copied off? (tools/qcopied) ----------
# A separate small program: metadata only (name, size, mtime), one listing
# per folder, no file contents read; folders marked safe as in spec 9.1 D3-D6.

$(B)/qcopied/qcopied: $(ROOT)/tools/qcopied/qcopied.c
	@mkdir -p $(dir $@) && $(CC) -O2 -g -std=gnu17 -Wall -Wextra -Wshadow $(WERROR) -o $@ $< -lpthread

## watch [EVERY=10]: watch every running qclone for leaks (memory, open files by kind,
##   threads), a line each EVERY seconds; waits for one to start, stops when none is
##   left. Counts only, no paths (tools/watch-qclone.sh).
watch:
	@cd $(ROOT) && $(LOGGED) tools/watch-qclone.sh $(or $(EVERY),10)

## qcopied: build build/qcopied/qcopied
qcopied: $(B)/qcopied/qcopied

## qcopied-test: qcopied's tests on generated trees under build/qcopied/t (plain, ASan+UBSan, TSan)
qcopied-test:
	@cd $(ROOT) && $(MAKE) --no-print-directory $(B)/qcopied/qcopied && \
	$(CC) -O1 -g -std=gnu17 -Wall -Wextra $(WERROR) -fsanitize=address,undefined -fno-omit-frame-pointer -o $(B)/qcopied/qcopied-asan tools/qcopied/qcopied.c -lpthread && \
	$(CC) -O1 -g -std=gnu17 -fsanitize=thread -o $(B)/qcopied/qcopied-tsan tools/qcopied/qcopied.c -lpthread && \
	$(LOGGED) sh -c 'for b in qcopied qcopied-asan qcopied-tsan; do echo "== $$b"; tools/qcopied/test.sh build/qcopied/$$b || exit 1; done'

## qcopied-check SRC=/path DEST="/path [/path...]" OUT=/path [ARGS="--no-mtime ..."]: is
##   everything under SRC copied somewhere under DEST? Metadata only; reads no file's contents.
##   Reports (with paths) go to OUT, which must exist and be outside SRC and DEST:
##   safe-dirs.txt, not-copied.txt, errors.txt, summary.txt. The log gets counts only;
##   logged by cleanlog, which redacts the paths in the recorded command line.
qcopied-check:
	@test -n "$(SRC)" -a -n "$(DEST)" -a -n "$(OUT)" || { echo 'usage: make qcopied-check SRC=/path DEST="/path [/path...]" OUT=/path [ARGS="--no-mtime ..."]'; exit 2; }
	@cd $(ROOT) && $(MAKE) --no-print-directory $(B)/qcopied/qcopied && mkdir -p "$(OUT)" && cleanlog -n $@ -- build/qcopied/qcopied $(ARGS) -o "$(OUT)" "$(SRC)" $(DEST)
