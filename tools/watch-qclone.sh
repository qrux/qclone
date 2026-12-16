#!/usr/bin/env bash
# watch-qclone.sh [INTERVAL] -- watch every running qclone for leaks of
# anything the system hands out. Waits for a qclone to start, samples each one
# every INTERVAL seconds (default 10), and stops when none is left.
#
# Per process:
#   rss_MB, foot_MB  resident memory, and phys_footprint (Activity Monitor's)
#   fds              open descriptors, split by kind: reg (files), dir
#                    (folders), pipe (pipes, FIFOs, unix sockets), kq
#                    (kqueues), sock (network sockets), oth (the rest)
#   thr              threads
#   ports            Mach ports (IOKit objects, from the disk counters, are
#                    held through these)
#   kids, zomb       child processes (smartctl, ...) and those never reaped
#   csw, flt, pgin   context switches, page faults, page-ins (cumulative)
#   cpu              CPU percent now
# System-wide, to catch what a process can leak in the kernel's name:
#   sys_files        open files on the whole system (kern.num_files)
#   vnodes           vnodes in use (kern.num_vnodes)
#   sysv             System V IPC objects: message queues, shared memory,
#                    semaphore sets (ipcs; qclone uses none, so it should stay put)
#   uprocs           this user's processes (against kern.maxprocperuid)
# The limits these run into are printed once at the start.
#
# Not counted because qclone has none to leak: POSIX semaphores and shared
# memory (no sem_open or shm_open in src/); IOKit objects are Mach port rights,
# so they're in ports.
#
# Counts only: no paths or file names are printed (lsof's names are never
# asked for), so the log stays clean. A leak shows as a count that climbs and
# never comes back down while the copy's own work stays level.
set -uo pipefail

interval="${1:-10}"
say() { printf '%s %s\n' "$(date -u +%H:%M:%S)" "$*"; }

lim() { sysctl -n "$1" 2>/dev/null || echo '?'; }
say "limits: files per process $(lim kern.maxfilesperproc), files $(lim kern.maxfiles)," \
	"vnodes $(lim kern.maxvnodes), processes per user $(lim kern.maxprocperuid)," \
	"SysV shm segments $(lim kern.sysv.shmmni), semaphore sets $(lim kern.sysv.semmni)," \
	"POSIX semaphores $(lim kern.posix.sem.max); launchd's open files $(launchctl limit maxfiles 2>/dev/null | awk '{print $2 "/" $3}')"
# qpids lists the qclones to watch: installed ones only. A qclone run from a
# build folder (make test, make release's tests and tarball check) is not
# the copy being watched, and would end the watch when it exits.
qpids() {
	local p exe
	for p in $(pgrep -x qclone); do
		exe=$(ps -o comm= -p "$p" 2>/dev/null)
		case "$exe" in */build/*) continue ;; esac
		[ -n "$exe" ] && echo "$p"
	done
}

say "waiting for qclone to start"
until [ -n "$(qpids)" ]; do sleep 2; done

hdr() {
	printf '%-8s %-6s %-9s %7s %7s %5s %4s %4s %4s %3s %4s %3s %4s %6s %4s %4s %9s %9s %6s %5s %9s %8s %4s %6s\n' \
		time pid elapsed rss_MB foot_MB fds reg dir pipe kq sock oth thr ports kids zomb csw flt pgin cpu sys_files vnodes sysv uprocs
}
hdr
n=0
while pids=$(qpids); [ -n "$pids" ]; do
	files=$(sysctl -n kern.num_files 2>/dev/null)
	vnodes=$(sysctl -n kern.num_vnodes 2>/dev/null)
	sysv=$(ipcs -a 2>/dev/null | awk '/^[mqs] /' | wc -l | tr -d ' ')
	uprocs=$(ps -U "$(id -u)" -o pid= 2>/dev/null | wc -l | tr -d ' ')
	for p in $pids; do
		et=$(ps -o etime= -p "$p" 2>/dev/null | tr -d ' ')
		[ -n "$et" ] || continue
		rss=$(ps -o rss= -p "$p" | tr -d ' ')
		foot=$(footprint -p "$p" 2>/dev/null | awk '/phys_footprint:/ {v=$2; u=$3} END {
			if (u ~ /^G/) v *= 1024; else if (u ~ /^K/) v /= 1024; printf "%.0f", v }')
		# lsof -F t: one "t<type>" line per descriptor; names are not asked for.
		read -r fds reg dir pipe kq sock <<<"$(lsof -n -P -p "$p" -F t 2>/dev/null | awk '
			/^t/ { n++; t = substr($0, 2)
			       if (t == "REG") r++; else if (t == "DIR") d++
			       else if (t == "PIPE" || t == "FIFO" || t == "unix") q++
			       else if (t == "KQUEUE") k++
			       else if (t == "IPv4" || t == "IPv6" || t == "systm" || t == "NPOLICY") s++ }
			END { printf "%d %d %d %d %d %d", n, r, d, q, k, s }')"
		thr=$(ps -M -p "$p" 2>/dev/null | tail -n +2 | wc -l | tr -d ' ')
		read -r ports csw flt pgin <<<"$(top -l 1 -pid "$p" -stats ports,csw,faults,pageins 2>/dev/null |
			tail -1 | awk '{ gsub(/[+-]/, ""); print $1, $2, $3, $4 }')"
		# top's one-sample %CPU is always 0; ps's is a decaying average
		cpu=$(ps -o %cpu= -p "$p" 2>/dev/null | tr -d ' ')
		kids=$(pgrep -P "$p" 2>/dev/null | wc -l | tr -d ' ')
		zomb=$(ps -A -o ppid=,stat= 2>/dev/null | awk -v p="$p" '$1 == p && $2 ~ /^Z/' | wc -l | tr -d ' ')
		printf '%-8s %-6s %-9s %7d %7s %5d %4d %4d %4d %3d %4d %3d %4d %6s %4d %4d %9s %9s %6s %5s %9s %8s %4s %6s\n' \
			"$(date -u +%H:%M:%S)" "$p" "$et" $((rss / 1024)) "${foot:-?}" \
			"$fds" "$reg" "$dir" "$pipe" "$kq" "$sock" $((fds - reg - dir - pipe - kq - sock)) "$thr" \
			"${ports:-?}" "$kids" "$zomb" "${csw:-?}" "${flt:-?}" "${pgin:-?}" "${cpu:-?}" "${files:-?}" "${vnodes:-?}" \
			"${sysv:-?}" "${uprocs:-?}"
	done
	n=$((n + 1))
	[ $((n % 30)) -eq 0 ] && hdr
	sleep "$interval"
done
say "no qclone left running"
