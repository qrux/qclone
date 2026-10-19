#!/bin/sh
# borg-check.sh: diff qachunk's shared vectors against Borg 2.0's own
# goldilocks-aes and toeplitz-aes kernels (make borg-check).
#
# Downloads borgbackup 2.0.0b25's source (PyPI) into build/borg, refuses it
# unless its SHA-256 matches, compiles driver.c once per hash against Borg's
# kernel and OpenSSL (Homebrew's openssl@3), and diffs the output with
# tests/vectors/chunks.txt. Exits non-zero on any difference.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../.." && pwd)
url=https://files.pythonhosted.org/packages/75/06/64d786a496abe28e8aee6702f4c0ffa142b9b9b8b0377fb85d2af2cbbb5f/borgbackup-2.0.0b25.tar.gz
sum=038d8ed202993fe9477e10ed582c0fc3a9be31a9f09030ff1cbe950cd6b3abb6
ssl=${OPENSSL:-/opt/homebrew/opt/openssl@3}
out=$repo/build/borg

mkdir -p "$out"
cd "$out"
if [ ! -f borg.tar.gz ] || [ "$(shasum -a 256 borg.tar.gz | cut -d' ' -f1)" != "$sum" ]; then
	echo "downloading borgbackup 2.0.0b25"
	curl -sSfL -o borg.tar.gz.part "$url"
	got=$(shasum -a 256 borg.tar.gz.part | cut -d' ' -f1)
	if [ "$got" != "$sum" ]; then
		echo "borg-check: SHA-256 mismatch ($got); refusing it" >&2
		rm -f borg.tar.gz.part
		exit 1
	fi
	mv borg.tar.gz.part borg.tar.gz
fi
rm -rf src && mkdir src && tar xzf borg.tar.gz -C src --strip-components 4 borgbackup-2.0.0b25/src/borg/chunkers
echo "borgbackup 2.0.0b25, SHA-256 $sum"

b3=$repo/vendor/blake3
B3SRC="$b3/blake3.c $b3/blake3_dispatch.c $b3/blake3_portable.c"
case $(uname -m) in arm64|aarch64) B3SRC="$B3SRC $b3/blake3_neon.c";; *) B3SRC="$B3SRC -DBLAKE3_NO_SSE2 -DBLAKE3_NO_SSE41 -DBLAKE3_NO_AVX2 -DBLAKE3_NO_AVX512";; esac

: > borg.txt
for h in GL TP; do
	case $h in GL) impl=goldilocks_aes_impl.c;; TP) impl=toeplitz_aes_impl.c;; esac
	cc -O2 -std=gnu11 -w -DBORG_$h -I src -I "$b3" -I "$ssl/include" -o driver_$h \
		"$here/driver.c" "src/$impl" $B3SRC "$ssl/lib/libcrypto.a"
	./driver_$h >> borg.txt
done
grep -v '^#' "$repo/tests/vectors/chunks.txt" > qachunk.txt
if ! diff -u qachunk.txt borg.txt; then
	echo "borg-check: Borg's kernels cut differently from qachunk" >&2
	exit 1
fi
echo "borg-check: Borg's kernels and qachunk agree on all $(grep -c chunks borg.txt) vector sets ($(grep -vc chunks borg.txt) chunks)"
