/* fold_darwin.c: whether a volume tells names apart by case, on macOS. */
#if defined(__APPLE__)
#include "copier/internal.h"

#include <unistd.h>

/* cp_case_sensitive asks the volume holding path whether names differ by case
 * (APFS and HFS+ usually say no). Unknown counts as no: folding only makes
 * duplicate detection stricter. */
bool cp_case_sensitive(const char *path) { return pathconf(path, _PC_CASE_SENSITIVE) == 1; }
#endif
