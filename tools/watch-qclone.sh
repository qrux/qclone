#!/usr/bin/env bash
# watch-qclone.sh [INTERVAL] -- watch every running qclone for leaks: memory
# (resident and phys_footprint), open file descriptors by kind, threads.
# Waits for a qclone to start, samples each one every INTERVAL seconds
# (default 10), and stops when none is left. Counts only: no paths or file
# names are printed (lsof's names are never read), so the log stays clean.
#
# A leak shows as a count that climbs and never comes back down, while the
# copy's own work (files in flight, reads flying) stays level.
set -uo pipefail

interval="${1:-10}"
say() { printf '%s %s\n' "$(date -u +%H:%M:%S)" "$*"; }

say "waiting for qclone to start"
until pgrep -x qclone >/dev/null; do sleep 2; done

printf '%-8s %-7s %-9s %8s %8s %6s %5s %5s %5s %5s %4s\n' \
	time pid elapsed rss_MB foot_MB fds reg dir pipe other thr
while pids=$(pgrep -x qclone); [ -n "$pids" ]; do
	for p in $pids; do
		et=$(ps -o etime= -p "$p" 2>/dev/null | tr -d ' ') || continue
		[ -n "$et" ] || continue
		rss=$(ps -o rss= -p "$p" | tr -d ' ')
		foot=$(footprint -p "$p" 2>/dev/null | awk '/phys_footprint:/ {v=$2; u=$3} END {
			if (u ~ /^G/) v *= 1024; else if (u ~ /^K/) v /= 1024; printf "%.0f", v }')
		# lsof -F t: one "t<type>" line per descriptor; names are not asked for.
		read -r fds reg dir pipe <<<"$(lsof -n -P -p "$p" -F t 2>/dev/null | awk '
			/^t/ { n++; t = substr($0, 2); if (t == "REG") r++; else if (t == "DIR") d++;
			       else if (t == "PIPE" || t == "FIFO" || t == "unix") q++ }
			END { printf "%d %d %d %d", n, r, d, q }')"
		thr=$(ps -M -p "$p" 2>/dev/null | tail -n +2 | wc -l | tr -d ' ')
		printf '%-8s %-7s %-9s %8d %8s %6d %5d %5d %5d %5d %4d\n' \
			"$(date -u +%H:%M:%S)" "$p" "$et" $((rss / 1024)) "${foot:-?}" \
			"$fds" "$reg" "$dir" "$pipe" $((fds - reg - dir - pipe)) "$thr"
	done
	sleep "$interval"
done
say "no qclone left running"
