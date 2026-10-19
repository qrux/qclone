/* syncfs_linux_other.c: other Linux architectures: not looked up, so the
 * flush falls back to fsync. */
#if defined(__linux__) && !defined(__x86_64__) && !defined(__aarch64__)
#include "copier/internal.h"

const long cp_sys_syncfs = 0;
#endif
