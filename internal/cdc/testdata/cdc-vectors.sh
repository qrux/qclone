#!/bin/sh
# cdc-vectors.sh: check internal/cdc's cuts on spec qclone-v7.3 5.8.9's
# vectors against an independent C reference (fastcdc_ref.c, written from
# the spec's text) and, once RevFS's chunker implements FastCDC, against
# RevFS's own chunker.c too (spec 5.8.10). Exits non-zero on any difference.
#
# REVFS names RevFS's source tree (default ~/jorp/revfs/repos/revfs). That
# tree is read-only: this script only reads it, and builds into a temporary
# folder of its own, removed on exit.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../../.." && pwd)
REVFS=${REVFS:-$HOME/jorp/revfs/repos/revfs}

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT INT TERM

cc -O2 -o "$tmp/fastcdc_ref" "$here/fastcdc_ref.c"
"$tmp/fastcdc_ref" > "$tmp/c.txt"
echo "C reference's cuts:"
cat "$tmp/c.txt"

(cd "$repo" && CDC_CUTS_OUT="$tmp/go.txt" go test -count=1 -run '^TestPrintCuts$' ./internal/cdc/ > "$tmp/gotest.txt" 2>&1) || {
	cat "$tmp/gotest.txt" >&2
	echo "cdc-vectors: go test failed" >&2
	exit 1
}
echo "Go package's cuts:"
cat "$tmp/go.txt"

if ! diff -u "$tmp/c.txt" "$tmp/go.txt"; then
	echo "cdc-vectors: the Go package and the C reference cut differently" >&2
	exit 1
fi
echo "Go and the C reference agree."

chunker=$REVFS/src/chunker.c
if [ -f "$chunker" ] && grep -qiE 'fastcdc|mask_s' "$chunker"; then
	cc -O2 -DUSE_REVFS -I"$REVFS/include" -o "$tmp/revfs_cuts" "$here/fastcdc_ref.c" "$chunker"
	"$tmp/revfs_cuts" > "$tmp/revfs.txt"
	echo "RevFS's cuts:"
	cat "$tmp/revfs.txt"
	if ! diff -u "$tmp/c.txt" "$tmp/revfs.txt"; then
		echo "cdc-vectors: RevFS's chunker cuts differently" >&2
		exit 1
	fi
	echo "RevFS's chunker agrees."
else
	echo "RevFS's chunker is the old gear chunker; skipping its half"
fi
