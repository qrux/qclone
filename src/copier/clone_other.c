/* clone_other.c: cloning a file elsewhere: a plain copy. */
#if !defined(__APPLE__)
#include "copier/internal.h"

int cp_clone_file(const char *src, const char *dst, qerr *err) { return cp_copy_plain(src, dst, err); }
#endif
