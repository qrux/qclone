/* reader.h: how a reader other than the dispatcher (v8's healthy-drive
 * reader, src/ssdread, and its degraded fallback) hands a file's bytes to the
 * scan, without going through the dispatcher. Internal to the scan.
 *
 * An SSD group's reader is four calls run.c makes (ssd.c has the
 * dispatcher's): ssd_start before the group's walk, ssd_push for each file
 * found (its size is f->m.size, never 0: empty files are done at once),
 * ssd_idle after each ROOT's walk (wait until every file pushed is finished,
 * so ROOTs on one disk are read one after another, 5.6.1), and ssd_finish
 * after the last (no more files; wait for the reader). A reader that
 * replaces them keeps g->pending (files pushed and not finished) for
 * ssd_idle's wait, or brings its own.
 *
 * For each file, the reader:
 *   1. scan_reading_begin: the file's stream is made and the display lists
 *      it as being read;
 *   2. scan_reading_open: opens it through the FS seam and checks it's the
 *      file the walk saw (the descriptor stays the reading's:
 *      scan_reading_finish runs the after-read check on it, then closes it;
 *      a reader that closes its own descriptors can be handed dup(fd));
 *   3. reads with scan_reading_read_at (it goes through a test's simulated
 *      disk when there is one) or its own pread, counts every read's bytes
 *      with scan_reading_count, and hands them over in file order with
 *      scan_reading_feed, from one thread at a time per file. Bytes fed at
 *      the cursor are chunked and named at once, and the buffer is the
 *      reader's again when feed returns; bytes fed past the cursor are copied
 *      into the hold until the gap before them is fed;
 *   4. scan_reading_finish, once, from any thread, with how it ended; that
 *      frees the reading.
 * Each call is safe from any thread; one file's feeds must not overlap. */
#ifndef QCLONE_SCAN_READER_H
#define QCLONE_SCAN_READER_H

#include "scan/internal.h"

/* How a file's reading ended. */
typedef enum {
	SCAN_END_COMPLETE,   /* every byte was read and fed: the after-read check, then it's counted (or listed as changed) */
	SCAN_END_UNREADABLE, /* open or a read failed (err says why): one error, not counted */
	SCAN_END_CHANGED,    /* it isn't the file the walk found (err from scan_reading_open), or a read came up short (err NULL) */
	SCAN_END_GIVEN_UP,   /* dropped or stopped part way: not reached, nothing logged */
} scan_end;

/* scan_reading_begin starts reading f: its stream, and its line in the
 * display. The reading is the caller's until scan_reading_finish. */
scan_reading *scan_reading_begin(scan *s, scan_file *f);

/* scan_reading_open opens r's file to read: its descriptor (r's; see
 * above), or -1 with err, and *changed (may be NULL) when the file there
 * isn't the one the walk found. Opening again returns the same descriptor
 * (or the same failure). */
int scan_reading_open(scan_reading *r, bool *changed, qerr *err);

/* scan_reading_read_at reads n bytes at off: the bytes read (short only at
 * the end of the file), or -1 with err. */
ssize_t scan_reading_read_at(scan_reading *r, void *b, size_t n, int64_t off, qerr *err);

/* scan_reading_count counts n bytes just read (the totals, the rates, the
 * display). */
void scan_reading_count(scan_reading *r, int64_t n);

/* scan_reading_inflight notes reads of r going out (+1) and coming back
 * (-1), for the display's "reading" mark. */
void scan_reading_inflight(scan_reading *r, int delta);

/* scan_reading_feed hands over n bytes read at off. It returns false once
 * the file's stream is dropped (nothing more of it is wanted). */
bool scan_reading_feed(scan_reading *r, int64_t off, const uint8_t *b, size_t n);

/* scan_reading_cursor is the first byte not yet fed in order. Lock-free. */
int64_t scan_reading_cursor(scan_reading *r);

/* scan_reading_finish ends r's file (how, and err for SCAN_END_UNREADABLE
 * and an open's SCAN_END_CHANGED), closes its descriptor, takes it off the
 * display, and frees r. */
void scan_reading_finish(scan_reading *r, scan_end how, const qerr *err);

/* scan_file_path is f's path, as it's opened (the caller frees it): for a
 * stall record, which goes to the error file, never to stdout or stderr. */
char *scan_file_path(scan *s, scan_file *f);

#endif
