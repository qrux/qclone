/* tag.h: puts Finder's yellow tag on an item while qclone is still copying
 * it, and takes it off when the item is done. It adds and removes only that
 * tag: any other tag the item has is left as it is, and an item that already
 * had a yellow tag of its own (copied from the source) keeps it.
 *
 * The tag is only a display. Whether a file is finished is still decided from
 * qclone's own state (part, map, .bad marker, size and time).
 *
 * On Linux there's no Finder, and com.apple. names can't be set there, so
 * nothing is done (spec v6.2 5.10.6, open).
 *
 * Tags are NUL-terminated strings: an attribute holding a tag with a NUL in
 * it reads as damaged (and is then left alone). */
#ifndef QCLONE_TAG_H
#define QCLONE_TAG_H

#include "base/base.h"

/* The attribute Finder keeps an item's tags in. */
#define TAG_ATTR "com.apple.metadata:_kMDItemUserTags"

/* Tags mean something here (macOS). */
extern bool tag_enabled;

/* Whether tags already hold a yellow tag. */
bool tag_has_yellow(char *const *tags, size_t n);

/* Puts path's tags in out (emptied first; none if it has none). 0 or -1. */
int tag_read(const char *path, strvec *out, qerr *err);

/* Puts the yellow tag on path, beside any tags it has. It does nothing when
 * path already has one, or when its tags can't be read (they're left alone
 * rather than risk losing them; the read's error is returned). 0 or -1. */
int tag_add(const char *path, qerr *err);

/* Takes the yellow tag off path, unless keep (the item's source had a yellow
 * tag of its own). Other tags stay; with none left, the attribute goes.
 * 0 or -1. */
int tag_remove(const char *path, bool keep, qerr *err);

/* Reads tags from the attribute's value into out (emptied first). 0, or -1
 * when it isn't a binary property list holding an array of strings. */
int tag_decode(const uint8_t *b, size_t n, strvec *out, qerr *err);

/* The attribute's value for tags, as Finder writes it (each tag's name, then
 * a newline and its color number when it has one); its length in *n. The
 * caller frees it. */
uint8_t *tag_encode(char *const *tags, size_t count, size_t *n);

#endif
