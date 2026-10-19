/* syncfs_linux_amd64.c: syncfs's number on x86-64 Linux. */
#if defined(__linux__) && defined(__x86_64__)
#include "copier/internal.h"

const long cp_sys_syncfs = 306; /* Go's syscall table for amd64 doesn't list syncfs */
#endif
