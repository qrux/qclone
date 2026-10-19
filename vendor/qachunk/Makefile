# qachunk: the chunker (Chk-PHTE) and BLAKE3 that RevFS and qclone both link.
# Run `make` for the list.
#
# Each logged target's output shows live on the terminal and is saved by the
# project's log tool (log= in .treeflow/project-type) to
# _logs/<target>-<UTC stamp>.log at the repo root; say kk when it finishes.
# _logs must be the link into ~/jorp/qachunk/logs (make -C ~/jorp proj-qachunk).
# Nothing here reads or prints private paths: the tests and the bench use
# generated data only.
#
# For a consumer (RevFS, qclone): `make -C <qachunk> lib O=<their build dir>`
# builds <O>/libqachunk.a and puts qachunk.h and blake3.h in <O>/include.
# `lib` is quiet and unlogged on purpose: it runs inside the consumer's own
# logged build.

SHELL := /bin/bash
ROOT  := $(patsubst %/,%,$(dir $(abspath $(firstword $(MAKEFILE_LIST)))))
# zig (linux-check) and openssl (borg-check) are Homebrew installs; the log
# tools are in ~/bin (treeflow).
export PATH := /opt/homebrew/bin:$(HOME)/bin:$(PATH)
LOG    := $(shell sed -n 's/^log=//p' $(ROOT)/.treeflow/project-type 2>/dev/null)
LOGGED  = $(LOG) -n $@ --

CC     ?= cc
AR     ?= ar
O      ?= $(ROOT)/build
OPT    ?= -O3
# -ffile-prefix-map keeps this machine's paths out of the objects.
CFLAGS_QAC = $(OPT) -std=c11 -Wall -Wextra -Wshadow -D_DEFAULT_SOURCE -D_DARWIN_C_SOURCE \
             -I$(ROOT)/include -I$(ROOT)/vendor/blake3 -ffile-prefix-map=$(ROOT)/=qachunk/

MACHINE := $(shell $(CC) -dumpmachine 2>/dev/null)
SRC     := $(addprefix $(ROOT)/src/,aes.c goldilocks.c toeplitz.c chunker.c)
B3      := $(ROOT)/vendor/blake3
B3_SRC  := $(B3)/blake3.c $(B3)/blake3_dispatch.c $(B3)/blake3_portable.c
# BLAKE3's SIMD: NEON on arm64 (blake3_impl.h turns it on by itself there, so
# its file must be compiled in); on x86-64 the intrinsics files, each with its
# own instruction set flag, picked at run time by blake3_dispatch.c.
ifneq (,$(filter aarch64% arm64%,$(MACHINE)))
B3_SRC  += $(B3)/blake3_neon.c
B3_X86  :=
else ifneq (,$(filter x86_64%,$(MACHINE)))
B3_X86  := sse2 sse41 avx2 avx512
else
CFLAGS_QAC += -DBLAKE3_NO_SSE2 -DBLAKE3_NO_SSE41 -DBLAKE3_NO_AVX2 -DBLAKE3_NO_AVX512 -DBLAKE3_USE_NEON=0
B3_X86  :=
endif
FLAG_sse2   := -msse2
FLAG_sse41  := -msse4.1
FLAG_avx2   := -mavx2
FLAG_avx512 := -mavx512f -mavx512vl

OBJ := $(patsubst $(ROOT)/%.c,$(O)/obj/%.o,$(SRC) $(B3_SRC)) \
       $(foreach x,$(B3_X86),$(O)/obj/vendor/blake3/blake3_$(x).o)

.DEFAULT_GOAL := help
.PHONY: help lib build test bench vectors borg-check linux-check clean

help:
	@grep -E '^## ' $(firstword $(MAKEFILE_LIST)) | sed 's/^## /  /'

## lib [O=dir]: build O/libqachunk.a and O/include/{qachunk.h,blake3.h} (default O=build);
##   quiet and unlogged, for RevFS's and qclone's own builds
lib: $(O)/libqachunk.a $(O)/include/qachunk.h $(O)/include/blake3.h

$(O)/libqachunk.a: $(OBJ)
	@rm -f $@ && $(AR) rcs $@ $^

$(O)/obj/%.o: $(ROOT)/%.c $(wildcard $(ROOT)/include/*.h $(ROOT)/src/*.h) $(B3)/blake3.h $(B3)/blake3_impl.h
	@mkdir -p $(dir $@) && $(CC) $(CFLAGS_QAC) -c -o $@ $<

$(O)/obj/vendor/blake3/blake3_%.o: $(B3)/blake3_%.c $(B3)/blake3.h $(B3)/blake3_impl.h
	@mkdir -p $(dir $@) && $(CC) $(CFLAGS_QAC) $(FLAG_$*) -c -o $@ $<

$(O)/include/%.h: $(ROOT)/include/%.h
	@mkdir -p $(dir $@) && cp $< $@

$(O)/include/blake3.h: $(B3)/blake3.h
	@mkdir -p $(dir $@) && cp $< $@

$(O)/test_qachunk: $(ROOT)/tests/test_qachunk.c lib
	@$(CC) $(CFLAGS_QAC) -o $@ $< $(O)/libqachunk.a

$(O)/bench: $(ROOT)/bench/bench.c lib
	@$(CC) $(CFLAGS_QAC) -o $@ $< $(O)/libqachunk.a -lpthread

## build: the library, its tests and the bench, into build/
build:
	@cd $(ROOT) && $(LOGGED) sh -c '$(MAKE) --no-print-directory $(O)/test_qachunk $(O)/bench && echo built build/libqachunk.a, build/test_qachunk, build/bench'

## test: AES and BLAKE3 against their published vectors; the digests, every kernel's cut test
##   and the framing against slow references written from the definitions; streaming in every
##   buffer split; chunk sizes against the distribution the parameters predict; two keys; a
##   one-byte shift; and the shared vectors in tests/vectors/chunks.txt (a few seconds)
test:
	@cd $(ROOT) && $(LOGGED) sh -c '$(MAKE) --no-print-directory $(O)/test_qachunk && build/test_qachunk --blake3 tests/vectors/blake3_test_vectors.json --vectors tests/vectors/chunks.txt'

## bench [MIB=128]: chunking and BLAKE3 from memory, MB/s on 1 thread, on the performance
##   cores and on every core, for both hashes (RevFS v6.1 W4's logged MB/s per core)
bench:
	@cd $(ROOT) && $(LOGGED) sh -c '$(MAKE) --no-print-directory $(O)/bench && build/bench $(or $(MIB),128)'

## vectors: rewrite tests/vectors/chunks.txt from this build. Only when the cuts are meant to
##   change (it breaks dedup against every store chunked before); commit it with the change
vectors:
	@cd $(ROOT) && $(LOGGED) sh -c '$(MAKE) --no-print-directory $(O)/test_qachunk && build/test_qachunk --write-vectors > tests/vectors/chunks.txt && git diff --stat -- tests/vectors/chunks.txt'

## borg-check: compile Borg 2.0's own goldilocks-aes and toeplitz-aes kernels (borgbackup
##   2.0.0b25, downloaded and checked against its SHA-256; network) and diff their cuts of the
##   shared vectors' keys and inputs against tests/vectors/chunks.txt
borg-check:
	@cd $(ROOT) && $(LOGGED) probe/borg/borg-check.sh

## linux-check: compile the library and its tests for Linux (x86-64 and arm64, with zig cc);
##   doesn't run them (that needs a Linux machine)
linux-check:
	@cd $(ROOT) && $(LOGGED) sh -c 'for t in x86_64-linux-gnu aarch64-linux-gnu; do $(MAKE) --no-print-directory CC="zig cc -target $$t" AR="zig ar" O=$(ROOT)/build/linux-$$t $(ROOT)/build/linux-$$t/test_qachunk $(ROOT)/build/linux-$$t/bench || exit 1; echo linux $$t: build OK; done'

clean:
	rm -rf $(ROOT)/build
