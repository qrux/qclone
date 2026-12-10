/* out.c: where qclone's output goes (spec qclone-v7.3 8.9, as amended by
 * Q): its own output to the terminal's /dev/tty, and only when that's a
 * terminal; with none, nothing. stderr carries only refusal and bad-usage
 * lines, when there's no terminal (refuse), and a crash's backtrace
 * (crash.c). stdout carries only --help and --version (to_stdout), so the
 * release script and Homebrew's test can read the version. Nothing else in
 * qclone writes either; a test checks the source. */
#include "cmd/qclone/qclone.h"

#include "ssdread/ssdread.h"
#include "ui/ui.h"

#include <unistd.h>

/* refuse reports why qclone won't start, and returns its exit status. With
 * a terminal, the lines go there, followed by the paths of the arguments
 * they name; with none, the lines alone go to stderr, since they name
 * flags, arguments by number and at most a volume's mount point, never
 * anything inside a volume. Either way one more line says --help lists the
 * codes, and the usage text isn't printed. This is the only place qclone
 * writes to stderr, but for a crash's backtrace. */
int refuse(int term, exit_refusal *r)
{
	int w = term >= 0 ? term : STDERR_FILENO;
	sbuf b = {0};
	for (size_t i = 0; i < r->lines.n; i++)
		sb_printf(&b, "%s\n", r->lines.v[i]);
	if (term >= 0)
		for (size_t i = 0; i < r->paths.n; i++)
			sb_printf(&b, "%s\n", r->paths.v[i]);
	sb_printf(&b, "%s\n", EXIT_HELP_LINE);
	write_all(w, b.s, b.n);
	sb_free(&b);
	int code = r->code;
	exit_refusal_free(r);
	return code;
}

/* to_stdout prints --help's or --version's text. It's the only place qclone
 * writes to stdout (Q's amendment to qclone-v7.3: those two are the
 * exceptions to "nothing on stdout"). */
void to_stdout(const char *s) { write_all(STDOUT_FILENO, s, strlen(s)); }

/* say writes to the terminal, when there is one. */
void say(int term, const char *fmt, ...)
{
	if (term < 0)
		return;
	va_list ap;
	va_start(ap, fmt);
	char *s = xvasprintf(fmt, ap);
	va_end(ap);
	write_all(term, s, strlen(s));
	free(s);
}

void say_write(void *ctx, const char *s, size_t n) { write_all((int)(intptr_t)ctx, s, n); }

/* The help. The number of performance cores is the machine's (v8 Behavior
 * 4.1: the workers' default). */
static const char usage_head[] =
    "usage: qclone [flags] SRC [SRC...] DST\n"
    "       qclone --survey [--layout L] FOLDER\n"
    "       qclone --scan [flags] FOLDER [FOLDER...]\n"
    "       qclone --mask-study [flags] FOLDER [FOLDER...]\n"
    "       qclone --record-hashes [flags] FOLDER [FOLDER...]\n"
    "       qclone --remove-revfs-xattrs [--apply] [flags] FOLDER [FOLDER...]\n"
    "       qclone --make-key | --show-key | --recover-key\n"
    "\n"
    "Copies each SRC into the directory DST (created if missing):\n"
    "  qclone /path/to/source  DST    copies the directory: DST/source/...\n"
    "  qclone /path/to/source/ DST    copies what's inside it: DST/...\n"
    "Files already at DST with the same size and modification time are skipped.\n"
    "\n"
    "Each disk is solid state (ssd) or spinning (hdd), from what it says:\n"
    "  ssd -> ssd  read as below (lanes, tries, probes), written anywhere\n"
    "  ssd -> hdd  one writer, through the files in layout order; reads run ahead\n"
    "  hdd -> ssd  the source read in disk order, flat out; written anywhere\n"
    "  hdd -> hdd  disk order into a buffer, a subtree at a time; written in order\n"
    "\n"
    "Extended attributes are copied, all but old user.qrux.revfs.* hash records.\n"
    "Anything not finished wears Finder's yellow tag.\n"
    "\n"
    "flags:\n"
    "Reading an SSD: each 32 MiB of a file is a region, judged by its reads: fresh\n"
    "while they come back within 50 ms, slow (quarantined) once one doesn't. Once\n"
    "there's nothing new to look at, 8 slots probe slow regions again, oldest\n"
    "verdict first, in case they read fast now.\n"
    "\n"
    "  -j, --readers N      flying reads at the start (default 4): reads of fresh\n"
    "                       regions. Raised 4 at a time while that makes them faster\n"
    "      --max-readers N  most flying reads, if you want a limit (default: none;\n"
    "                       they're raised only while that pays; 256 at most)\n"
    "      --slow-lane N    keep N reads of slow regions going, measured otherwise\n"
    "                       (from 4, at most the queue length less 8, or half a\n"
    "                       queue of 16 or less); 0: none\n"
    "      --queue N        most reads in flight in all, which with the default\n"
    "                       chunk is commands to the drive (default: measured at\n"
    "                       the start on fresh data, else 32)\n"
    "      --no-lanes       read every region alike, files in order, --readers at a\n"
    "                       time with one read each (rclone's way, to compare)\n"
    "      --chunk SIZE     bytes per read, e.g. 64K, 4M (default: the largest read\n"
    "                       the source disk takes in one command, at most 256K, so\n"
    "                       one read is one command; when the disk doesn't say,\n"
    "                       its own counters show it, and the chunk shrinks to fit)\n"
    "      --order ORDER    to an SSD: hash (default): by a hash of each path, among\n"
    "                       the next 1,024 files found, to mix old and new data;\n"
    "                       dfs: depth first, names sorted; dirent: depth first, as\n"
    "                       the disk lists them\n"
    "      --fixed          don't tune: keep --readers and --slow-lane as given\n"
    "\n"
    "Spinning disks:\n"
    "      --layout L       the order files land on a spinning destination: finder\n"
    "                       (each folder's files in Finder's order, then its\n"
    "                       folders) or unix (names byte by byte, files and folders\n"
    "                       together). Default: finder on APFS and HFS+, else unix\n"
    "      --buffer SIZE    RAM for reading ahead of the writer, e.g. 16G (default:\n"
    "                       the smaller of free and half of available memory)\n"
    "      --scratch FOLDER a folder on a spare SSD for what the RAM can't hold\n"
    "      --medium-src ssd|hdd, --medium-dst ssd|hdd\n"
    "                       override what a disk says it is (enclosures and RAID\n"
    "                       controllers can say the wrong thing)\n"
    "      --no-erc         don't cap a spinning source's error recovery at 7 s\n"
    "                       (smartctl -l scterc,70,70, tried when smartctl is there)\n"
    "A spinning source is read in three phases: a sweep in disk order that skips\n"
    "past any read slower than 0.5 s; a gentle return to what was skipped; then a\n"
    "grind of what still fails. A disk that shows a problem (a read error, its own\n"
    "error counters moving, a stall) gets nothing written to it; a destination\n"
    "with a problem stops the copy.\n"
    "\n"
    "      --verify         read each file back from the destination, past the\n"
    "                       cache, and check it against what was written\n"
    "      --errors FILE    where errors go (default: <timestamp>-qclone-errors.txt\n"
    "                       here)\n"
    "      --rescue         install files that have unreadable spots, with zeros\n"
    "                       there (each spot is listed in the error file; a later\n"
    "                       run tries those spots again)\n"
    "      --cached         read and write through the OS file cache\n"
    "      --plain          no full-screen display: a status line every 10 seconds\n"
    "                       on the terminal\n"
    "      --no-color       no colors\n"
    "      --simulate degraded|failing|bridged|spinning|weak\n"
    "                       pretend the source is a degraded SSD (for a demo or a\n"
    "                       test); \"failing\" adds some sectors that can't be read;\n"
    "                       \"bridged\" is one behind a bridge that cuts reads into\n"
    "                       64K commands, 32 at a time in the drive; \"spinning\" is\n"
    "                       a spinning disk with files scattered over it; \"weak\"\n"
    "                       adds weak spots that stall it\n"
    "      --survey         don't copy: report how FOLDER's files sit on their disk\n"
    "                       (extents, gaps, how far the layout is from disk order)\n"
    "      --version        print the version and exit\n"
    "  -h, --help           this help\n"
    "\n"
    "An interrupted copy resumes: rerun the same command and each file carries on\n"
    "from where it stopped. A spot the source can't read is narrowed down to 4 KiB;\n"
    "without --rescue that file isn't installed, and a rerun retries just its\n"
    "unreadable spots.\n"
    "\n"
    "Scanning (writes nothing in the folders it reads):\n"
    "      --scan           don't copy: count how much of the folders' data is\n"
    "                       duplicated, by whole files and by chunks, as RevFS\n"
    "                       would store it. Volumes must be mounted noatime (or\n"
    "                       read-only). A healthy SSD is read front to back, as\n"
    "                       many reads at once as the drive takes; one that shows\n"
    "                       trouble is read cautiously, as copy mode reads.\n"
    "                       Counts, sizes and extensions on the terminal; files\n"
    "                       are listed only in --duplog's file\n"
    "      --duplog FILE    also write every duplicated file's paths to FILE (JSON\n"
    "                       Lines; queries in queries/duplog/: most-copies.jq,\n"
    "                       most-wasted.jq, biggest.jq). If the scan stops\n"
    "                       early, FILE is still written, marked partial\n"
    "      --files-only     whole files only: faster, but chunk sharing isn't\n"
    "                       measured. Run a full scan once per drive\n"
    "      --cross-mounts   enter other volumes under a folder\n"
    "      --ignore-noatime scan a volume not mounted noatime anyway; reading may\n"
    "                       change access times\n"
    "      --buffer SIZE    the memory budget: the scan stops at it (default: half\n"
    "                       of available memory)\n"
    "      --workers N      threads that chunk and name on an SSD (default: the\n"
    "                       performance cores, ";
static const char usage_tail[] =
    " of them)\n"
    "      --mask-study     don't copy or scan: compare Chk-PHTE's candidate masks\n"
    "                       on the folders' data; numbers only\n"
    "      --create-mask-stats FILE\n"
    "                       with --mask-study: also write its numbers to FILE\n"
    "\n"
    "Hash records (writes one attribute to each file it reads, and nothing else):\n"
    "      --record-hashes  read every file under the folders, as --scan reads, and\n"
    "                       write its keyed hash record: HMAC-SHA256 of its bytes\n"
    "                       under the treeflow.ai file key, with its size,\n"
    "                       modification time and hash time, in the attribute\n"
    "                       user.ai.treeflow.file.hmac-sha256. A file whose record\n"
    "                       is fresh (made under the key, after the file last\n"
    "                       changed) isn't read again; a stale one is replaced. A\n"
    "                       file that can't be read, changes while it's read, or is\n"
    "                       dated in the future gets none, and keeps any it had.\n"
    "                       Symlinks are never followed. Touch ID opens the key.\n"
    "                       No noatime rule: access times may change. A volume\n"
    "                       mounted read-only is refused. Takes --scan's reading\n"
    "                       flags, --cross-mounts and --errors\n"
    "\n"
    "Removing old hash records:\n"
    "      --remove-revfs-xattrs\n"
    "                       count the user.qrux.revfs.* attributes (old hash\n"
    "                       records) under the folders; with --apply, remove them.\n"
    "                       Nothing else is touched; symlinks are never followed;\n"
    "                       a volume mounted read-only is refused\n"
    "      --apply          with --remove-revfs-xattrs: remove, not just count\n"
    "\n"
    "The treeflow.ai file key (32 bytes, for keyed hash records shared by treeflow.ai\n"
    "tools), in ~/.config/treeflow.ai/file-key.json (or $TREEFLOW_FILE_KEY), sealed\n"
    "to this Mac's Secure Enclave: Touch ID opens it, once per run that needs it.\n"
    "The key itself is never written or shown.\n"
    "      --make-key       make the key, seal it, and show ten recovery codes,\n"
    "                       once; no Touch ID. Needs a terminal. Never replaces a\n"
    "                       key file, and doesn't make its folder\n"
    "      --show-key       what the key file holds and what opens it; no Touch\n"
    "                       ID, and the key isn't opened\n"
    "      --recover-key    asks for one recovery code, opens the key with it (no\n"
    "                       Touch ID), seals it to this Mac's Secure Enclave again\n"
    "                       and uses the code up. The key stays the same, so its\n"
    "                       records stay good. Needs a terminal\n"
    "\n"
    "Errors never go to the terminal; they go to the error file, which is only\n"
    "created if there is an error. Everything else qclone prints goes to the\n"
    "terminal (/dev/tty) and never to standard output, except this help and\n"
    "--version, which go to standard output: with no terminal it prints nothing\n"
    "else, and the exit status says how it went.\n"
    "\n"
    "Exit status:\n"
    "  0    done\n"
    "  1    done, with errors: files that couldn't be read or copied, or changed\n"
    "       while read, attributes --remove-revfs-xattrs couldn't remove, or files\n"
    "       --record-hashes couldn't record (the error file lists them)\n"
    "  2    bad usage: an unknown flag, a bad value, or a missing or extra argument\n"
    "  3    --scan, --mask-study or --record-hashes stopped at its memory budget\n"
    "       (see --buffer); what it had is written, marked partial\n"
    "  4    stopped by an internal error (details in the error file)\n"
    "  10   refused: a volume isn't mounted noatime (or read-only); remount it\n"
    "       noatime as the message says, or pass --ignore-noatime\n"
    "  11   refused: an output (--duplog, --create-mask-stats, --errors, or the\n"
    "       default error file here) would be inside a folder given\n"
    "  12   refused: --duplog or --create-mask-stats names a file that already\n"
    "       exists, or --make-key finds a key file\n"
    "  13   refused: an output can't be created\n"
    "  14   refused: one folder given is inside another\n"
    "  15   refused: a folder given isn't a folder, or can't be opened\n"
    "  16   refused: flags that don't go together (a copying flag with --scan,\n"
    "       two modes at once, --apply without --remove-revfs-xattrs, ...)\n"
    "  17   refused: --buffer leaves no room for the SSD hold (give 1.25G or more)\n"
    "  18   refused: --remove-revfs-xattrs or --record-hashes on a volume mounted\n"
    "       read-only\n"
    "  19   refused: a source doesn't exist, or isn't a file, folder or link\n"
    "  20   refused: the destination exists and isn't a folder\n"
    "  21   refused: copying into itself (the destination inside a source, a\n"
    "       source inside the destination, or a source onto itself)\n"
    "  22   refused: two sources would be copied to the same place\n"
    "  23   refused: qclone's key is needed and there's no key file (--make-key)\n"
    "  24   refused: Touch ID was canceled, so qclone's key wasn't opened\n"
    "  25   refused: no Secure Enclave can make or load qclone's key (or not a Mac)\n"
    "  26   refused: Touch ID can't be asked for here (no login session on screen)\n"
    "  27   refused: the key file is damaged or isn't sealed to this Mac, or a\n"
    "       recovery code doesn't open it\n"
    "  28   refused: --make-key or --recover-key with no terminal (the codes are\n"
    "       shown, or asked for, only there)\n"
    "  130  stopped (Ctrl-C, SIGTERM or SIGHUP); --scan and --mask-study write\n"
    "       what they had, marked partial; --record-hashes keeps the records it\n"
    "       wrote\n"
    "A refusal changes nothing and creates nothing. Its reason goes to the\n"
    "terminal, or with no terminal to stderr as a short line that names no\n"
    "path but, at most, a volume's mount point.\n";

char *usage_text(void) { return xasprintf("%s%d%s", usage_head, ssdread_pcores(), usage_tail); }

char *quote(const char *p) { return ui_shell_quote(p); }

/* crash_to sends a crash's traceback (a fault, an internal error, SIGQUIT)
 * to the error file as well as stderr, when the user named one with
 * --errors: on a terminal, the full-screen display can hide stderr. The
 * file is created now, through the mode's own checks, rather than at the
 * first error. open is the mode's error-file function. */
void crash_to(const char *named, int (*open)(void *ctx, qerr *err), void *ctx)
{
	if (named == NULL || named[0] == 0)
		return;
	int fd = open(ctx, NULL);
	if (fd >= 0)
		crash_set_file(fd);
}
