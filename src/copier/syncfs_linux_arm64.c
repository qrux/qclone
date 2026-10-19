/* syncfs_linux_arm64.c: syncfs's number on arm64 Linux. */
#if defined(__linux__) && defined(__aarch64__)
#include "copier/internal.h"

const long cp_sys_syncfs = 267;
#endif
