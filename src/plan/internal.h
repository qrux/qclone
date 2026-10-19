/* internal.h: the plan module's shared unexported pieces: Go's filepath
 * and strings behaviors that base doesn't have, and the off-macOS Finder
 * compare. Not for other modules. */
#ifndef QCLONE_PLAN_INTERNAL_H
#define QCLONE_PLAN_INTERNAL_H

#include "plan/plan.h"

/* Go's filepath.Join of two elements: empty elements are ignored, the
 * result is cleaned, and two empty elements give "" (base's path_join gives
 * "." there). The caller's. */
char *plan_join(const char *a, const char *b);

/* Go's filepath.EvalSymlinks (Unix): path with every symlink in it
 * resolved, component by component, kept relative when path is relative,
 * and cleaned. NULL with err when a component doesn't exist or can't be
 * read ("lstat <path>: ..."), when a non-final component isn't a directory
 * (code ENOTDIR), or after 255 links ("EvalSymlinks: too many links"). */
char *plan_eval_symlinks(const char *path, qerr *err);

/* Go's syscall.Errno text for code: strerror's, with its first letter
 * lowercased unless the second is a capital ("permission denied"), or
 * "errno N" for one strerror doesn't know. Into out, which it returns. */
const char *plan_errno_text(int code, char out[128]);

/* Go's utf8.DecodeRune: the rune at s (n bytes left), its width in *w;
 * U+FFFD with width 1 for an invalid or short encoding. */
int32_t plan_decode_rune(const char *s, size_t n, size_t *w);

/* Go's unicode.ToLower for the scripts a file name is likely to use (see
 * sort.c for the ranges covered); other runes are returned unchanged. */
int32_t plan_rune_lower(int32_t r);

/* Go's strings.ToLower: each rune lowered, an invalid byte replaced by
 * U+FFFD (as strings.Map does), ASCII-only input copied fast. The caller's. */
char *plan_to_lower(const char *s);

/* Finder's name order where the system's own compare isn't there (off
 * macOS): letter case ignored, runs of digits compared by value (IMG_2
 * before IMG_10), and bytes to break a tie. True when a sorts before b. */
bool plan_less_finder(const char *a, const char *b);

/* One directory entry as a walk lists it (Go's fs.DirEntry): its name, and
 * whether it's a directory by the type the listing gave. info is filled
 * only when the listing didn't give a type and it had to be looked up. */
typedef struct {
	char *name;
	bool is_dir;
	bool have_info;
	struct stat info;
} plan_dent;

/* Puts a folder's entries in the order s takes them (sort.c). */
void plan_sort_entries(plan_sort s, plan_dent *ents, size_t n);

#endif
