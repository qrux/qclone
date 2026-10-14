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
# files, and qclone itself never prints a file name to stdout (names go to
# the terminal's /dev/tty only). Tests build with -trimpath, so a panic's
# stack trace names source files by module path, not by where the clone is.

SHELL := /bin/bash
ROOT  := $(patsubst %/,%,$(dir $(abspath $(firstword $(MAKEFILE_LIST)))))
# Go is a Homebrew install; the log tools are in ~/bin (treeflow).
export PATH := /opt/homebrew/bin:$(HOME)/bin:$(PATH)
LOG    := $(shell sed -n 's/^log=//p' $(ROOT)/.treeflow/project-type)
LOGGED  = $(LOG) -n $@ --
# Stricter, for output that may carry paths under ~ (Homebrew's cache): redacts them.
CLEANLOGGED = cleanlog -n $@ --
DEMO   := build/demo
# -trimpath and -s -w keep this machine's paths (and so the home folder's name)
# out of the binaries: no source paths, no symbol or debug tables.
# The version is the latest tag (v0.1.0 -> 0.1.0), or the commit when there is none.
BUILD_VERSION := $(shell git -C $(ROOT) describe --tags --always --dirty 2>/dev/null | sed 's/^v//')
GOBUILD = go build -trimpath -ldflags "-s -w -X main.version=$(or $(BUILD_VERSION),dev)"
# qclone-sign, the Swift helper that signs with the Secure Enclave (CryptoKit has no C
# interface, and the keychain route needs entitlements a command-line tool can't have).
# Built from a relative path, so no source path in it names this machine.
SIGNBUILD = swiftc -O -o build/qclone-sign cmd/qclone-sign/main.swift
BUILDALL  = $(GOBUILD) -o build/qclone ./cmd/qclone && $(GOBUILD) -o build/mkdemo ./cmd/mkdemo && $(SIGNBUILD)
.DEFAULT_GOAL := help
.PHONY: help build test demo demo-fixed demo-rescue install license-probe release brew-check tuner-diag sign-bench survey mtime-probe demo-spinning linux-check

help:
	@grep -E '^## ' $(firstword $(MAKEFILE_LIST)) | sed 's/^## /  /'

## build: build build/qclone, build/qclone-sign (its Secure Enclave signer) and the demo-data
##   generator
build:
	@cd $(ROOT) && $(LOGGED) sh -c '$(BUILDALL) && echo built build/qclone and build/qclone-sign'

## test: go vet, then every test with the race detector (includes copies against a simulated
##   degraded SSD; about 40 seconds)
test:
	@cd $(ROOT) && $(LOGGED) sh -c 'go vet ./... && go test -trimpath -race -count=1 ./...'

## demo: copy about 1 GB of generated files with --simulate degraded, so you can watch the
##   display, the stuck reads and the tuner at work on a pretend failing SSD (about a
##   minute). The display draws on the terminal; the log gets a status line every 10 s.
demo:
	@cd $(ROOT) && $(LOGGED) sh -c '$(BUILDALL) && build/mkdemo $(DEMO)/src && rm -rf $(DEMO)/dst && build/qclone --simulate degraded --no-sign --errors $(DEMO)/errors.txt $(DEMO)/src/ $(DEMO)/dst'

## demo-spinning: the demo tree from a simulated spinning disk with weak spots, onto a
##   destination treated as spinning (finder layout), so you can watch the sweep skip past
##   weak spots, then the gentle return and the grind, and the buffer feeding the writer.
##   Ends with status 1: a few weak spots never read, and those files stay unfinished.
demo-spinning:
	@cd $(ROOT) && $(LOGGED) sh -c '$(BUILDALL) && build/mkdemo $(DEMO)/src && rm -rf $(DEMO)/dst-spinning && { build/qclone --simulate weak --medium-dst hdd --no-sign --errors $(DEMO)/errors-spinning.txt $(DEMO)/src/ $(DEMO)/dst-spinning || test $$? -eq 1; }'

## demo-fixed: the same copy the way rclone copies, to compare: 4 files at once, one 1M read
##   each, in order, no lanes, never tuned
demo-fixed:
	@cd $(ROOT) && $(LOGGED) sh -c '$(BUILDALL) && build/mkdemo $(DEMO)/src && rm -rf $(DEMO)/dst && build/qclone --simulate degraded --no-sign --fixed --no-lanes --readers 4 --chunk 1M --order dfs --errors $(DEMO)/errors.txt $(DEMO)/src/ $(DEMO)/dst'

## demo-rescue: the copy from a simulated failing SSD that has some unreadable sectors: once
##   plain (unreadable spots mapped to 4 KiB, those files kept unfinished), then again with
##   --rescue (only the spots are read again; the files are installed with zeros there). Both
##   runs end with status 1, as any run with unreadable spots does; that is expected here.
demo-rescue:
	@cd $(ROOT) && $(LOGGED) sh -c '$(BUILDALL) && build/mkdemo $(DEMO)/src && rm -rf $(DEMO)/dst-rescue && { build/qclone --simulate failing --no-sign --errors $(DEMO)/errors-1.txt $(DEMO)/src/ $(DEMO)/dst-rescue || test $$? -eq 1; } && { build/qclone --simulate failing --no-sign --rescue --errors $(DEMO)/errors-2.txt $(DEMO)/src/ $(DEMO)/dst-rescue || test $$? -eq 1; }'

## install: build, then copy qclone and qclone-sign to ~/bin
install:
	@cd $(ROOT) && $(LOGGED) sh -c '$(BUILDALL) && install -m 755 build/qclone build/qclone-sign ~/bin/ && echo installed ~/bin/qclone and ~/bin/qclone-sign'

## survey VOL=folder [LAYOUT=finder|unix]: how the files under a folder sit on their disk
##   (spec v6.2 5.2, a measurement): extents per file, the gaps between extents in disk
##   order, and how far the copy's order is from disk order. Read-only: metadata only, no
##   file data, nothing written. Numbers only; logged by cleanlog, which redacts the
##   folder's path in the recorded command line.
survey:
	@test -n "$(VOL)" || { echo "usage: make survey VOL=/path/to/folder [LAYOUT=finder|unix]"; exit 2; }
	@cd $(ROOT) && $(GOBUILD) -o build/qclone ./cmd/qclone && cleanlog -n $@ -- build/qclone --survey $(if $(LAYOUT),--layout $(LAYOUT)) "$(VOL)"

## mtime-probe DIR=folder: does the file system holding a folder keep nanosecond times, drop
##   the fraction, or round it (spec v6.2 5.11.1 item 35: run it on an HFS+ disk)? Makes
##   one hidden file there, sets its time five ways, reads each back, removes it. Logged
##   by cleanlog (the folder's path is redacted).
mtime-probe:
	@test -n "$(DIR)" || { echo "usage: make mtime-probe DIR=/path/to/folder/on/the/disk"; exit 2; }
	@cd $(ROOT) && $(GOBUILD) -o build/qclone ./cmd/qclone && cleanlog -n $@ -- build/qclone --mtime-probe "$(DIR)"

## sign-bench: how fast the Secure Enclave signs (spec v6.2 5.11.7, a measurement): asks for
##   Touch ID once (the first run also makes the key, once ever, in ~/Library/Application
##   Support/qclone), then makes 500 signatures through the same helper a copy uses and
##   checks each; prints the rate and the spread. No file names or paths.
sign-bench:
	@cd $(ROOT) && $(LOGGED) sh -c '$(BUILDALL) && build/qclone --sign-bench 500'

## linux-check: vet and compile qclone and every test for Linux (amd64 and arm64); it
##   doesn't run them (that needs a Linux machine)
linux-check:
	@cd $(ROOT) && $(LOGGED) sh -c 'for a in amd64 arm64; do GOOS=linux GOARCH=$$a go vet ./... && GOOS=linux GOARCH=$$a go build -o /dev/null ./cmd/qclone && for p in $$(go list ./...); do GOOS=linux GOARCH=$$a go test -c -o /dev/null $$p || exit 1; done && echo linux/$$a: vet and build OK; done'

## license-probe: which licenses Homebrew's tools use (all, and Go-built), qclone's third-party
##   Go modules, and each candidate license's length; writes probe/licenses/out/ (network)
license-probe:
	@cd $(ROOT) && $(LOGGED) python3 -I probe/licenses/probe.py

## release VERSION=x.y.z [DRY_RUN=1]: publish a version through the Homebrew tap. A new
##   version: checks main is clean and pushed, runs vet and the tests, tags vx.y.z and pushes
##   the tag. Then (new or existing tag) builds GitHub's tarball the formula's way, writes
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

## tuner-diag: copy the demo tree through the simulated drive in hash order, dfs order, and
##   rclone's way, then through the simulated bridged drive with v4's 256K reads and with one
##   command per read; print each one's time, the queue measured, what was in flight in each
##   lane, how many fresh files were quarantined, what the probes found, and every decision
##   of both tuners; several minutes. For working on the tuners.
tuner-diag:
	@cd $(ROOT) && $(LOGGED) sh -c 'go build -o build/mkdemo ./cmd/mkdemo && build/mkdemo $(DEMO)/src && QCLONE_DIAG_SRC=$$PWD/$(DEMO)/src go test -trimpath -count=1 -run "TestDiag" -v -timeout 30m ./internal/copier/'
