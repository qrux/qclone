#!/bin/bash
# qcopied's tests: generated trees under build/qcopied/t, never real data.
# usage: tools/qcopied/test.sh BINARY
set -u
BIN=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
T=$ROOT/build/qcopied/t
pass=0 fail=0
ok()   { pass=$((pass+1)); echo "ok   $1"; }
bad()  { fail=$((fail+1)); echo "FAIL $1"; }
check() { if [ "$2" = "$3" ]; then ok "$1"; else bad "$1"; printf '  want: %s\n  got:  %s\n' "$3" "$2"; fi; }
mk()   { mkdir -p "$(dirname "$1")" && printf '%s' "$2" > "$1" && touch -t "${3:-202001011200}" "$1"; }

fresh() {
	chmod -R u+rwx "$T" 2>/dev/null; rm -rf "$T"
	mkdir -p "$T/src" "$T/dst" "$T/out"
	# a: all copied, same paths
	mk "$T/src/a/1.txt" one;   mk "$T/dst/a/1.txt" one
	mk "$T/src/a/2.txt" two;   mk "$T/dst/a/2.txt" two
	# b: one file missing
	mk "$T/src/b/1.txt" one;   mk "$T/dst/b/1.txt" one
	mk "$T/src/b/gone.txt" x
	# c: empty folder, safe
	mkdir -p "$T/src/c"
	# d/e: nested, copied to another place entirely, plus a .DS_Store not copied
	mk "$T/src/d/e/deep.bin" deepdata;  mk "$T/dst/elsewhere/deep.bin" deepdata
	mk "$T/src/d/.DS_Store" junk
	mk "$T/src/d/._deep.bin" junk
	# f: same name and size, the copy a day newer: found
	mk "$T/src/f/t.txt" tt 202001011200; mk "$T/dst/f/t.txt" tt 202001021200
	# q: same name and size, the copy a day older: missing
	mk "$T/src/q/u.txt" tt 202001021200; mk "$T/dst/q/u.txt" tt 202001011200
	# g: same name, size differs
	mk "$T/src/g/s.txt" abc;  mk "$T/dst/g/s.txt" abcd
	# h: a symlink, copied as a symlink
	mkdir -p "$T/src/h" "$T/dst/h"; ln -s target "$T/src/h/l"; ln -s target "$T/dst/h/l"
	# i: a FIFO: can't be vouched for
	mkdir -p "$T/src/i"; mkfifo "$T/src/i/p"
	# j: a folder that can't be read
	mk "$T/src/j/k/x.txt" x; mk "$T/dst/j/k/x.txt" x; chmod 000 "$T/src/j/k"
	# m: copied with an mtime 1s off (FAT rounding): found with the default slop
	mk "$T/src/m/r.txt" rr 202001011200.01; mk "$T/dst/m/r.txt" rr 202001011200.00
	# n: holds only empty folders
	mkdir -p "$T/src/n/o/p"
	# s: a folder that stalls (test hook)
	mk "$T/src/s/stall/x.txt" x; mk "$T/dst/s/stall/x.txt" x
}
sorted() { sort "$1" | tr '\n' ' ' | sed 's/ $//'; }

# 1. the plain run
fresh
"$BIN" -o "$T/out" "$T/src" "$T/dst" > "$T/stdout.txt" 2>&1; rc=$?
check "complete run exits 0" "$rc" 0
check "safe-dirs" "$(sed "s|^$T/src/||" "$T/out/safe-dirs.txt" | sort | tr '\n' ' ' | sed 's/ $//')" \
	"a c d f h m n s"
check "not-copied" "$(cut -f1,2 "$T/out/not-copied.txt" | sed "s|$T/src/||" | sort | tr '\n' ' ' | sed 's/ $//')" \
	"$(printf 'missing\tb/gone.txt missing\tg/s.txt missing\tq/u.txt special\ti/p')"
check "errors: j/k unreadable" "$(cut -f1,2,4 "$T/out/errors.txt" | sed "s|$T/src/||" | tr '\n' ' ' | sed 's/ $//')" \
	"$(printf 'source\tlist\tj/k')"
check "summary says complete" "$(head -1 "$T/out/summary.txt")" complete
check "stdout has no paths" "$(grep -c "$T" "$T/stdout.txt")" 0

# 2. --no-mtime finds q
"$BIN" --no-mtime -o "$T/out" "$T/src" "$T/dst" > /dev/null 2>&1
check "--no-mtime: q safe" "$(grep -c "/src/q$" "$T/out/safe-dirs.txt")" 1

# 3. --mtime-slop 0 loses m
"$BIN" --mtime-slop 0 -o "$T/out" "$T/src" "$T/dst" > /dev/null 2>&1
check "--mtime-slop 0: m not safe" "$(grep -c "/src/m$" "$T/out/safe-dirs.txt")" 0

# 4. --no-ignore: d not safe (its .DS_Store wasn't copied)
"$BIN" --no-ignore -o "$T/out" "$T/src" "$T/dst" > /dev/null 2>&1
check "--no-ignore: d not safe" "$(grep -c "/src/d$" "$T/out/safe-dirs.txt")" 0

# 5. everything copied: only the top folder is listed
fresh
chmod u+rwx "$T/src/j/k"
rm -rf "$T/src/b" "$T/src/q" "$T/src/g" "$T/src/i" "$T/src/j"
"$BIN" -o "$T/out" "$T/src" "$T/dst" > /dev/null 2>&1; rc=$?
check "all copied: exit 0" "$rc" 0
check "all copied: only SOURCE listed" "$(cat "$T/out/safe-dirs.txt")" "$T/src"

# 6. a stalled folder: the watchdog gives up, the run still completes
fresh
QCOPIED_TEST_STALL_NAME=stall "$BIN" --timeout 1 -o "$T/out" "$T/src" "$T/dst" > /dev/null 2>&1; rc=$?
check "stall: exit 0" "$rc" 0
check "stall: s not safe" "$(grep -c "/src/s$" "$T/out/safe-dirs.txt")" 0
check "stall: a still safe" "$(grep -c "/src/a$" "$T/out/safe-dirs.txt")" 1
check "stall: reported" "$(grep -c "^source	stalled	.*/src/s/stall$" "$T/out/errors.txt")" 1

# 7. --max-stalls 1: stops, partial reports, exit 3
QCOPIED_TEST_STALL_NAME=stall "$BIN" --timeout 1 --max-stalls 1 -o "$T/out" "$T/src" "$T/dst" > /dev/null 2>&1; rc=$?
check "max-stalls: dest walk stalls too, exit 3" "$rc" 3
check "max-stalls: summary partial" "$(cut -c1-7 "$T/out/summary.txt")" partial

# 8. Ctrl-C during the SOURCE walk: partial reports, exit 3
mkdir -p "$T/src2/ok" "$T/src2/zz/stall"; mk "$T/src2/ok/1.txt" one; mk "$T/dst2/a/1.txt" one
QCOPIED_TEST_STALL_NAME=stall "$BIN" --timeout 600 -o "$T/out" "$T/src2" "$T/dst2" > /dev/null 2>&1 &
pid=$!; sleep 1; kill -INT $pid; wait $pid; rc=$?
check "ctrl-c: exit 3" "$rc" 3
check "ctrl-c: summary partial" "$(head -c7 "$T/out/summary.txt")" partial
check "ctrl-c: finished folder still safe" "$(grep -c "/src2/ok$" "$T/out/safe-dirs.txt")" 1
check "ctrl-c: SOURCE itself not safe" "$(grep -cx "$T/src2" "$T/out/safe-dirs.txt")" 0

# 9. refusals
"$BIN" -o "$T/src/a" "$T/src" "$T/dst" > /dev/null 2>&1; check "OUTDIR inside SOURCE refused" "$?" 2
"$BIN" -o "$T/out" "$T/src" "$T/src/a" > /dev/null 2>&1; check "overlap refused" "$?" 2
"$BIN" "$T/src" "$T/dst" > /dev/null 2>&1; check "no -o: usage" "$?" 2

# 10. many files: the bulk listing's buffer refills
fresh
mkdir -p "$T/src/big" "$T/dst/big"
for i in $(seq 1 3000); do printf x > "$T/src/big/file-with-a-longish-name-$i"; done
cp -Rp "$T/src/big/." "$T/dst/big/"
"$BIN" -o "$T/out" "$T/src" "$T/dst" > /dev/null 2>&1
check "3000 files: big safe" "$(grep -c "/src/big$" "$T/out/safe-dirs.txt")" 1

chmod -R u+rwx "$T" 2>/dev/null; rm -rf "$T"
echo "qcopied tests: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
