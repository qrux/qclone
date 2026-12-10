#!/bin/bash
# hashbench.sh: make hash-bench's steps (BLAKE3 against SHA-256; Q, December
# 10th, 2026). Runs build/hashbench, then times the command-line tools on one
# 1 GiB file of random bytes, read from the page cache (it's read once first).
# Everything happens in a folder of its own under /private/tmp, removed at the
# end. Prints CSV (algo,size,GB/s) and no paths.
set -euo pipefail
d=$(mktemp -d /private/tmp/qclone-hashbench.XXXXXX)
trap 'rm -rf "$d"' EXIT
build/hashbench "$d"
f="$d/cli.bin"
head -c 1073741824 /dev/urandom > "$f"
cat "$f" > /dev/null
tool() { # name, command...
	local name=$1 best=0 t0 t1 r
	shift
	for pass in 1 2 3; do
		t0=$(perl -MTime::HiRes=time -e 'printf "%.6f", time')
		"$@" "$f" > /dev/null
		t1=$(perl -MTime::HiRes=time -e 'printf "%.6f", time')
		r=$(echo "1.073741824 / ($t1 - $t0)" | bc -l)
		best=$(echo "if ($r > $best) $r else $best" | bc -l)
	done
	printf '%s,1GiB,%.2f\n' "$name" "$best"
}
tool shasum-cli shasum -a 256
tool sha256sum-cli sha256sum
tool openssl-sha256-cli openssl dgst -sha256
if command -v b3sum > /dev/null; then
	tool b3sum-cli b3sum
else
	echo "b3sum-cli,1GiB,not installed"
fi
